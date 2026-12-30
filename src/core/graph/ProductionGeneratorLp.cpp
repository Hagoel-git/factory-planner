#include "core/graph/ProductionGeneratorLpInternal.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"

#include <absl/log/log.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <queue>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/NumberFormat.h"
#include "core/data/NodeEvaluator.h"

namespace {

using operations_research::MPConstraint;
using operations_research::MPSolver;
using operations_research::MPSolverParameters;
using operations_research::MPVariable;

using generator_detail::CapturedReducedCosts;
using generator_detail::GenerateContext;
using generator_detail::kInfDist;
using generator_detail::kScaledZeroEps;
using generator_detail::kZeroEps;
using generator_detail::LinearCost;
using generator_detail::LpTerms;
using generator_detail::StageFlow;
using generator_detail::StageLockHandle;
using generator_detail::bindLinearCost;
using generator_detail::cleanScaledVal;
using generator_detail::createGlopSolver;
using generator_detail::isCancelled;
using generator_detail::resourceDisplayName;
using generator_detail::solveGlopWithRetry;
using generator_detail::solveMinimizeStage;
using generator_detail::toResourceDisplayRate;

constexpr double kExplicitAmbientRawScale = 0.02;
constexpr double kStrictExplicitAmbientRawScale = 0.3;
constexpr double kReadyIntermediateCappedScale = 0.01;
constexpr double kReadyIntermediateUnlimitedScale = 0.04;
constexpr double kNonExtractableRawPenalty = 500.0;
constexpr double kDisposalSinkBypWeight = 0.1;
constexpr size_t kMaxActiveRecycleHops = 4;
constexpr size_t kMaxEnrichmentRecipes = 48;
constexpr size_t kMaxEnrichmentChainsPerRes = 4;
constexpr size_t kMaxEnrichmentRounds = 2;

thread_local const MPSolver* g_relaxedGlopSolver = nullptr;

std::string formatResourceRate(
    const gamedata::GamePackage& pkg,
    std::string_view resId,
    double canonicalPerS,
    gamedata::RateUnit unit,
    numfmt::DisplayPrecision precision) {
    const double dispVal = toResourceDisplayRate(pkg, resId, canonicalPerS, unit);
    const std::string kindUnit = pkg.resourceDisplayUnit(resId);
    if (pkg.isResourceRateInvariant(resId)) {
        if (auto si = numfmt::parseSiUnit(kindUnit)) {
            return numfmt::formatSiScaled(dispVal, *si, precision).combined();
        }
        std::string num = numfmt::formatNumber(dispVal, precision);
        return kindUnit.empty() ? num : (num + " " + kindUnit);
    }
    std::string num = numfmt::formatNumber(dispVal, precision);
    std::string suffix = kindUnit.empty()
        ? gamedata::rateUnitSuffix(unit)
        : (kindUnit + gamedata::rateUnitSuffix(unit));
    if (!suffix.empty() && suffix.front() != '/') {
        return num + " " + suffix;
    }
    return num + suffix;
}

CapturedReducedCosts captureUnscaledReducedCosts(
    const std::vector<MPVariable*>& xVars,
    const std::vector<MPVariable*>& uVars,
    const std::vector<MPVariable*>& sVars,
    double maxAbsCoeff,
    double unscaledObjVal) {
    CapturedReducedCosts out;
    out.x.assign(xVars.size(), 0.0);
    out.u.assign(uVars.size(), 0.0);
    out.s.assign(sVars.size(), 0.0);
    out.obj_scale = std::max(1.0, std::abs(unscaledObjVal));
    out.valid = true;

    const double scale = (maxAbsCoeff > 0.0 && std::isfinite(maxAbsCoeff)) ? maxAbsCoeff : 1.0;
    auto captureOne = [&](const MPVariable* var) -> double {
        if (!var || var->lb() != 0.0 || var->ub() <= 0.0) return 0.0;
        if (var->basis_status() == MPSolver::AT_LOWER_BOUND &&
            std::abs(var->solution_value()) <= kScaledZeroEps) {
            const double rc = var->reduced_cost() * scale;
            if (std::isfinite(rc) && rc > 0.0) {
                return rc;
            }
        }
        return 0.0;
    };
    for (size_t k = 0; k < xVars.size(); ++k) out.x[k] = captureOne(xVars[k]);
    for (size_t c = 0; c < uVars.size(); ++c) out.u[c] = captureOne(uVars[c]);
    for (size_t c = 0; c < sVars.size(); ++c) out.s[c] = captureOne(sVars[c]);
    return out;
}

// Kind-level normalization weight (1 / kindUnitScale), immune to per-resource median skew
// (e.g. a fluid appearing in bulk heat-exchanger recipes having a 500k L per-resource median).
double kindNormWeight(const GenerateContext& ctx, uint32_t resIdx) {
    if (resIdx >= ctx.pkg->resources.size()) return 1.0;
    const double s = ctx.index.kindUnitScale(ctx.pkg->resources[resIdx].kind);
    return (s > kZeroEps && std::isfinite(s)) ? (1.0 / s) : 1.0;
}

// Representative non-energy extra_port input summary for a recipe across its visible,
// non-blacklisted compatible machines. If any compatible machine can run the recipe without
// active non-energy extra inputs, returns an empty (zero-cost) summary; otherwise returns
// the minimum-input-mass compatible machine's extra inputs. Used by BFS trace-byproduct
// classification and producer ranking so zero-static-input profile recipes (e.g. Eye of
// Harmony consuming billions of L of H2/He via extra_ports) reflect true input mass.
struct RecipeExtraInputSummary {
    double total_in_norm = 0.0;
    double total_in_kind_norm = 0.0;
    double best_in_mass = -1.0;
    uint32_t primary_in = std::numeric_limits<uint32_t>::max();
    uint32_t sum_dist = 0;
    uint32_t in_count = 0;
    uint8_t non_ext_raw = 0;
};

RecipeExtraInputSummary summarizeRecipeExtraInputs(
    const GenerateContext& ctx,
    uint32_t rIdx,
    const std::vector<uint32_t>* distsOpt) {
    RecipeExtraInputSummary best;
    if (!ctx.recipeHasAnyExtraIn(rIdx)) return best;

    const gamedata::Recipe& rec = ctx.pkg->recipes[rIdx];
    const auto& eps = ctx.getRecipeExtraPorts(rIdx);
    if (eps.empty()) return best;

    struct MachAccum {
        uint32_t m_idx = 0;
        RecipeExtraInputSummary sum;
    };
    std::vector<MachAccum> perMach;
    perMach.reserve(4);

    for (const auto& ep : eps) {
        if (!ep.is_input || !ep.from_default_eval) continue;
        if (ctx.blacklistedMachines[ep.machine_idx]) continue;
        if (ctx.index.isRateInvariant(ep.res_idx)) continue;
        if (ep.amount_per_craft <= kZeroEps || !std::isfinite(ep.amount_per_craft)) continue;

        MachAccum* acc = nullptr;
        for (auto& pm : perMach) {
            if (pm.m_idx == ep.machine_idx) {
                acc = &pm;
                break;
            }
        }
        if (acc == nullptr) {
            if (!gamedata::isMachineVisibleForRecipe(
                    *ctx.pkg, ctx.index.entityVisibility(), ctx.globals,
                    ctx.pkg->machines[ep.machine_idx].id, rec.id)) {
                continue;
            }
            perMach.push_back(MachAccum{ep.machine_idx, RecipeExtraInputSummary{}});
            acc = &perMach.back();
        }

        const double w = ep.amount_per_craft * ctx.resourceNormWeight(ep.res_idx);
        acc->sum.total_in_norm += w;
        acc->sum.total_in_kind_norm += ep.amount_per_craft * kindNormWeight(ctx, ep.res_idx);
        ++acc->sum.in_count;
        if (w > acc->sum.best_in_mass) {
            acc->sum.best_in_mass = w;
            acc->sum.primary_in = ep.res_idx;
        }
        if (distsOpt != nullptr && ep.res_idx < distsOpt->size() &&
            (*distsOpt)[ep.res_idx] < std::numeric_limits<uint32_t>::max()) {
            acc->sum.sum_dist += (*distsOpt)[ep.res_idx];
        }
        if (ctx.index.isNaturalRaw(ep.res_idx) && !ctx.index.isExplicitRaw(ep.res_idx) &&
            ctx.index.packHasExtractors() && ctx.index.extractorsOf(ep.res_idx).empty()) {
            acc->sum.non_ext_raw = 1;
        }
    }
    if (perMach.empty()) return best;

    // If any visible non-blacklisted compatible machine runs this recipe with zero active
    // non-energy extra inputs, extra inputs are optional rather than inherent to the recipe.
    for (const std::string& mid : rec.compatible_machine_ids) {
        auto mit = ctx.pkg->machine_index.find(mid);
        if (mit == ctx.pkg->machine_index.end()) continue;
        const uint32_t mIdx = static_cast<uint32_t>(mit->second);
        if (ctx.blacklistedMachines[mIdx]) continue;
        if (!gamedata::isMachineVisibleForRecipe(*ctx.pkg, ctx.index.entityVisibility(), ctx.globals, mid, rec.id)) {
            continue;
        }
        bool hasExtra = false;
        for (const auto& pm : perMach) {
            if (pm.m_idx == mIdx) {
                hasExtra = true;
                break;
            }
        }
        if (!hasExtra) {
            return best;
        }
    }

    size_t bestIdx = 0;
    for (size_t i = 1; i < perMach.size(); ++i) {
        if (perMach[i].sum.total_in_norm < perMach[bestIdx].sum.total_in_norm) {
            bestIdx = i;
        }
    }
    return perMach[bestIdx].sum;
}

} // namespace

namespace generator_detail {

struct LpActiveModel {
    std::unique_ptr<operations_research::MPSolver> solver;
    std::vector<operations_research::MPVariable*> xVars;
    std::vector<operations_research::MPVariable*> uVars;
    std::vector<operations_research::MPVariable*> sVars;
    std::vector<operations_research::MPConstraint*> finiteExtCapRows;
    LpTerms stage1Terms;
    LpTerms stage2Terms;
    LpTerms termsPars;
};

GenerateContext::GenerateContext(
    std::shared_ptr<const gamedata::GamePackage> inPkg,
    const GeneratorRequest& inReq,
    const CatalogIncidenceIndex& inIndex,
    const gamedata::ResolvedGlobals& inGlobals,
    const std::vector<std::string>& inPreferredMachines,
    const std::unordered_map<std::string, gamedata::ParamValue>* inStoredGlobals,
    const std::atomic<bool>* inCancelFlag)
    : pkg(std::move(inPkg)),
      req(inReq),
      index(inIndex),
      globals(inGlobals),
      preferredMachines(inPreferredMachines),
      storedGlobals(inStoredGlobals),
      cancelFlag(inCancelFlag),
      lpModel(std::make_unique<LpActiveModel>()) {
    tTotalStart = absl::Now();
    result.stats.index_time_ms = index.buildTimeMs();
    if (req.capture_cone_trace) {
        result.cone_trace.emplace();
    }
}

GenerateContext::~GenerateContext() = default;

std::unique_ptr<MPSolver> createGlopSolver(const char* name) {
    auto solver = std::make_unique<MPSolver>(name, MPSolver::GLOP_LINEAR_PROGRAMMING);
    solver->SuppressOutput();
    solver->SetSolverSpecificParametersAsString("preprocessor_zero_tolerance: 1e-14");
    return solver;
}

MPSolver::ResultStatus solveGlopWithRetry(
    MPSolver& solver,
    bool allowFeasTolRelaxOnInfeasible,
    bool allowRetryOnSpuriousUnbounded,
    int64_t maxTotalMs,
    bool forceFreshBasis,
    bool* outUsedRelaxedFeasTol,
    GlopRetryHint* retryHint) {
    if (outUsedRelaxedFeasTol != nullptr) {
        *outUsedRelaxedFeasTol = false;
    }
    if (g_relaxedGlopSolver == &solver) {
        solver.SetSolverSpecificParametersAsString("preprocessor_zero_tolerance: 1e-14");
        g_relaxedGlopSolver = nullptr;
    }
    auto isTerminalStatus = [&](MPSolver::ResultStatus st) {
        return st == MPSolver::OPTIMAL ||
               (!allowRetryOnSpuriousUnbounded && st == MPSolver::UNBOUNDED) ||
               (!allowFeasTolRelaxOnInfeasible && st == MPSolver::INFEASIBLE);
    };
    auto isRetryableStatus = [&](MPSolver::ResultStatus st) {
        return st == MPSolver::ABNORMAL ||
               st == MPSolver::FEASIBLE ||
               (allowRetryOnSpuriousUnbounded && st == MPSolver::UNBOUNDED) ||
               (allowFeasTolRelaxOnInfeasible && st == MPSolver::INFEASIBLE);
    };

    // Guard the initial GLOP solve and retries with a shared wall-clock deadline so
    // degenerate simplex cycling on giant multi-order-of-magnitude cones cannot stall,
    // while restoring any caller-provided time limit on exit.
    const int64_t prevTimeLimitMs = solver.time_limit();
    struct TimeLimitRestorer {
        MPSolver& s;
        int64_t prevMs;
        ~TimeLimitRestorer() {
            s.SetTimeLimit(prevMs > 0 ? absl::Milliseconds(prevMs) : absl::ZeroDuration());
        }
    } restoreTimeLimit{solver, prevTimeLimitMs};

    const int64_t totalBudgetMs = (maxTotalMs > 0) ? maxTotalMs : 8000;
    const absl::Time deadline = absl::Now() + absl::Milliseconds(totalBudgetMs);
    const int64_t kInitialTimeLimitMs =
        std::min<int64_t>(5000, std::max<int64_t>(250, (totalBudgetMs * 6) / 10));
    constexpr int64_t kRetryTimeLimitMs = 1500;
    const auto remainingMs = [&]() -> int64_t {
        return static_cast<int64_t>(absl::ToInt64Milliseconds(deadline - absl::Now()));
    };
    const auto applyBudgetLimit = [&](int64_t capMs) -> bool {
        const int64_t rem = remainingMs();
        if (rem <= 0) return false;
        int64_t eff = std::min(capMs, rem);
        if (prevTimeLimitMs > 0 && prevTimeLimitMs < eff) {
            eff = prevTimeLimitMs;
        }
        solver.SetTimeLimit(absl::Milliseconds(std::max<int64_t>(50, eff)));
        return true;
    };

    // Immutable parameter presets: GLOPInterface ignores INCREMENTALITY_OFF, so retries call
    // solver.Reset() explicitly to clear GLOP's internal warm-start basis, and use DUAL
    // (use_dual_simplex = true) to actually differ from GLOP's unset default (primal).
    MPSolverParameters freshDefaultParams;
    freshDefaultParams.SetIntegerParam(MPSolverParameters::INCREMENTALITY, MPSolverParameters::INCREMENTALITY_OFF);

    MPSolverParameters noPresolveParams;
    noPresolveParams.SetIntegerParam(MPSolverParameters::INCREMENTALITY, MPSolverParameters::INCREMENTALITY_OFF);
    noPresolveParams.SetIntegerParam(MPSolverParameters::PRESOLVE, MPSolverParameters::PRESOLVE_OFF);

    MPSolverParameters noPresolveDualParams;
    noPresolveDualParams.SetIntegerParam(MPSolverParameters::INCREMENTALITY, MPSolverParameters::INCREMENTALITY_OFF);
    noPresolveDualParams.SetIntegerParam(MPSolverParameters::PRESOLVE, MPSolverParameters::PRESOLVE_OFF);
    noPresolveDualParams.SetIntegerParam(MPSolverParameters::LP_ALGORITHM, MPSolverParameters::DUAL);

    MPSolverParameters noScaleParams;
    noScaleParams.SetIntegerParam(MPSolverParameters::INCREMENTALITY, MPSolverParameters::INCREMENTALITY_OFF);
    noScaleParams.SetIntegerParam(MPSolverParameters::PRESOLVE, MPSolverParameters::PRESOLVE_OFF);
    noScaleParams.SetIntegerParam(MPSolverParameters::SCALING, MPSolverParameters::SCALING_OFF);

    constexpr int64_t kNoScaleCapMs = 350;
    MPSolver::ResultStatus status = MPSolver::NOT_SOLVED;
    bool presolveTimedOut = false;
    const auto solveFresh = [&](const MPSolverParameters& p, int64_t capMs) -> bool {
        if (!applyBudgetLimit(capMs)) return false;
        solver.Reset();
        status = solver.Solve(p);
        return true;
    };
    const auto verifyNoScale = [&](double tol) -> bool {
        return solver.VerifySolution(tol, /*log_errors=*/false);
    };

    const bool preferNoPresolve = (retryHint != nullptr && retryHint->prefer_no_presolve);
    if (preferNoPresolve) {
        if (forceFreshBasis) {
            solver.Reset();
        }
        applyBudgetLimit(kInitialTimeLimitMs);
        status = solver.Solve(noPresolveParams);
        if (status == MPSolver::OPTIMAL ||
            (!allowRetryOnSpuriousUnbounded && status == MPSolver::UNBOUNDED)) {
            return status;
        }
        if (!solveFresh(freshDefaultParams, kRetryTimeLimitMs)) return status;
        presolveTimedOut = (status == MPSolver::NOT_SOLVED);
        if (status == MPSolver::OPTIMAL) {
            retryHint->prefer_no_presolve = false;
            return status;
        }
        if (isTerminalStatus(status)) {
            return status;
        }
        if (isRetryableStatus(status) || status == MPSolver::NOT_SOLVED) {
            if (solveFresh(noScaleParams, std::min<int64_t>(kRetryTimeLimitMs, kNoScaleCapMs)) &&
                status == MPSolver::OPTIMAL) {
                if (verifyNoScale(1e-4)) {
                    return status;
                }
                status = MPSolver::ABNORMAL;
            }
        }
    } else {
        if (forceFreshBasis) {
            solver.Reset();
        }
        applyBudgetLimit(kInitialTimeLimitMs);
        status = forceFreshBasis ? solver.Solve(freshDefaultParams) : solver.Solve();
        if (isTerminalStatus(status)) {
            return status;
        }
        presolveTimedOut = (status == MPSolver::NOT_SOLVED);
        if (isRetryableStatus(status) || status == MPSolver::NOT_SOLVED) {
            // Try PRESOLVE_OFF (with GLOP scaling ON) first before SCALING_OFF so extreme
            // dynamic-range cones never accept numerically corrupted unscaled optima.
            if (solveFresh(noPresolveParams, kRetryTimeLimitMs)) {
                if (status == MPSolver::OPTIMAL) {
                    if (retryHint != nullptr) retryHint->prefer_no_presolve = true;
                    return status;
                }
                if (!allowRetryOnSpuriousUnbounded && status == MPSolver::UNBOUNDED) {
                    return status;
                }
            }
            if (solveFresh(noScaleParams, std::min<int64_t>(kRetryTimeLimitMs, kNoScaleCapMs)) &&
                status == MPSolver::OPTIMAL) {
                if (verifyNoScale(1e-4)) {
                    return status;
                }
                status = MPSolver::ABNORMAL;
            }
            if (!forceFreshBasis) {
                if (!solveFresh(freshDefaultParams, kRetryTimeLimitMs)) return status;
                presolveTimedOut |= (status == MPSolver::NOT_SOLVED);
                if (isTerminalStatus(status)) {
                    return status;
                }
            }
        }
    }

    // Final fallback for giant multi-order-of-magnitude cones where GLOP finds a valid
    // simplex optimum whose absolute residual |Ax - b| is ~2e-6..1e-5 (relative ~1e-11)
    // just above GLOP's default 1e-6 absolute solution_feasibility_tolerance.
    // Defer restoring defaults until the next solveGlopWithRetry() call so OR-Tools
    // MPSolverInterface::sync_status_ stays valid while callers read solution_value().
    // Never mutate retryHint->mode inside this relaxed fallback.
    if (isRetryableStatus(status) || status == MPSolver::NOT_SOLVED) {
        solver.SetSolverSpecificParametersAsString(
            "preprocessor_zero_tolerance: 1e-14\n"
            "solution_feasibility_tolerance: 1e-4\n");
        g_relaxedGlopSolver = &solver;
        solveFresh(noPresolveParams, kRetryTimeLimitMs);
        if (status != MPSolver::OPTIMAL && !presolveTimedOut) {
            solveFresh(freshDefaultParams, kRetryTimeLimitMs);
        }
        if (status != MPSolver::OPTIMAL) {
            if (solveFresh(noScaleParams, std::min<int64_t>(kRetryTimeLimitMs, kNoScaleCapMs)) &&
                status == MPSolver::OPTIMAL && !verifyNoScale(1e-3)) {
                status = MPSolver::ABNORMAL;
            }
        }
        if (status != MPSolver::OPTIMAL) {
            solveFresh(noPresolveDualParams, kRetryTimeLimitMs);
        }
        if (status == MPSolver::OPTIMAL && outUsedRelaxedFeasTol != nullptr) {
            *outUsedRelaxedFeasTol = true;
        }
    }
    return status;
}

MPSolver::ResultStatus solveMinimizeStage(
    MPSolver& solver,
    const LpTerms& terms,
    double& outObjectiveVal,
    double* outMaxAbsCoeff,
    bool allowFeasTolRelaxOnInfeasible,
    int64_t maxTotalMs,
    bool forceFreshBasis,
    bool* outUsedRelaxedFeasTol,
    GlopRetryHint* retryHint) {
    operations_research::MPObjective* obj = solver.MutableObjective();
    obj->Clear();
    double maxAbsCoeff = 0.0;
    for (const auto& [var, coeff] : terms) {
        if (var != nullptr && var->ub() > 0.0 && std::isfinite(coeff) && coeff != 0.0) {
            maxAbsCoeff = std::max(maxAbsCoeff, std::abs(coeff));
        }
    }
    if (outMaxAbsCoeff != nullptr) {
        *outMaxAbsCoeff = (maxAbsCoeff > 0.0) ? maxAbsCoeff : 1.0;
    }
    const double invScale = (maxAbsCoeff > 0.0) ? (1.0 / maxAbsCoeff) : 1.0;
    bool allNonNegativeBounded = true;
    for (const auto& [var, coeff] : terms) {
        if (var != nullptr && var->ub() > 0.0 && std::isfinite(coeff) && coeff != 0.0) {
            if (coeff < 0.0 || var->lb() < 0.0) {
                allNonNegativeBounded = false;
            }
            obj->SetCoefficient(var, obj->GetCoefficient(var) + coeff * invScale);
        }
    }
    obj->SetOptimizationDirection(false);
    const MPSolver::ResultStatus status = solveGlopWithRetry(
        solver, allowFeasTolRelaxOnInfeasible, allNonNegativeBounded, maxTotalMs, forceFreshBasis,
        outUsedRelaxedFeasTol, retryHint);
    if (status == MPSolver::OPTIMAL) {
        outObjectiveVal = (maxAbsCoeff > 0.0) ? (obj->Value() * maxAbsCoeff) : obj->Value();
    }
    return status;
}

LpTerms bindLinearCost(
    const LinearCost& cost,
    const std::vector<MPVariable*>& xVars,
    const std::vector<MPVariable*>& uVars,
    const std::vector<MPVariable*>& sVars) {
    LpTerms out;
    for (size_t k = 0; k < cost.x.size() && k < xVars.size(); ++k) {
        if (xVars[k] != nullptr && cost.x[k] != 0.0 && std::isfinite(cost.x[k])) {
            out.emplace_back(xVars[k], cost.x[k]);
        }
    }
    for (size_t c = 0; c < cost.u.size() && c < uVars.size(); ++c) {
        if (uVars[c] != nullptr && cost.u[c] != 0.0 && std::isfinite(cost.u[c])) {
            out.emplace_back(uVars[c], cost.u[c]);
        }
    }
    for (size_t c = 0; c < cost.s.size() && c < sVars.size(); ++c) {
        if (sVars[c] != nullptr && cost.s[c] != 0.0 && std::isfinite(cost.s[c])) {
            out.emplace_back(sVars[c], cost.s[c]);
        }
    }
    return out;
}

std::vector<MPVariable*> collectZeroVariablesByReducedCost(
    const std::vector<MPVariable*>& xVars,
    const std::vector<MPVariable*>& uVars,
    const std::vector<MPVariable*>& sVars,
    double objScale,
    double relTol) {
    std::vector<MPVariable*> varsToFix;
    double maxAbsRc = 0.0;
    auto scanMaxRc = [&](const MPVariable* var) {
        if (!var || var->basis_status() == MPSolver::BASIC) return;
        const double rc = var->reduced_cost();
        if (std::isfinite(rc)) {
            maxAbsRc = std::max(maxAbsRc, std::abs(rc));
        }
    };
    for (const MPVariable* v : xVars) scanMaxRc(v);
    for (const MPVariable* v : uVars) scanMaxRc(v);
    for (const MPVariable* v : sVars) scanMaxRc(v);

    if (maxAbsRc <= 1e-12 * std::max(1.0, objScale)) {
        return varsToFix;
    }

    // Under minimization, a non-basic variable at lb=0 with strictly positive reduced cost
    // is provably zero in every optimal solution of this stage. Collect BEFORE adding lock
    // rows so OR-Tools MPSolverInterface::sync_status_ remains synchronized.
    const double rcTol = std::max(relTol * std::max(1.0, objScale), relTol * std::max(1.0, maxAbsRc));
    auto collectZero = [&](MPVariable* var) {
        if (!var || var->lb() != 0.0 || var->ub() <= 0.0) return;
        if (var->basis_status() == MPSolver::AT_LOWER_BOUND &&
            std::abs(var->solution_value()) <= kScaledZeroEps) {
            const double rc = var->reduced_cost();
            if (std::isfinite(rc) && rc > rcTol) {
                varsToFix.push_back(var);
            }
        }
    };
    // Only fix candidate decision vars (xVars): fixing singleton slack uVars/sVars on trace
    // byproducts turns A'*x' ~ 1e-13..1e-8 into forcing constraints that falsely force x' = 0.
    for (MPVariable* v : xVars) collectZero(v);
    return varsToFix;
}

std::vector<std::pair<MPVariable*, double>> applyZeroVariableFixes(
    const std::vector<MPVariable*>& varsToFix) {
    std::vector<std::pair<MPVariable*, double>> fixedVars;
    fixedVars.reserve(varsToFix.size());
    for (MPVariable* v : varsToFix) {
        fixedVars.emplace_back(v, v->ub());
        v->SetUB(0.0);
    }
    return fixedVars;
}

StageLockHandle lockMinimizeStage(
    MPSolver& solver,
    const LpTerms& terms,
    double objectiveVal,
    double relTol,
    double absTol) {
    StageLockHandle handle;
    if (terms.empty()) {
        return handle;
    }

    double maxAbsCoeff = 0.0;
    bool allPositiveNonNeg = true;
    for (const auto& [var, coeff] : terms) {
        if (var == nullptr || var->ub() <= 0.0 || !std::isfinite(coeff) || coeff == 0.0) continue;
        maxAbsCoeff = std::max(maxAbsCoeff, std::abs(coeff));
        if (coeff < 0.0 || var->lb() < 0.0) {
            allPositiveNonNeg = false;
        }
    }
    if (maxAbsCoeff <= 0.0) {
        return handle;
    }

    if (allPositiveNonNeg && objectiveVal <= kScaledZeroEps) {
        for (const auto& [var, coeff] : terms) {
            if (var != nullptr && var->ub() > 0.0 && coeff > 0.0 && var->lb() <= 0.0) {
                handle.fixed_zero_vars.emplace_back(var, var->ub());
                var->SetUB(0.0);
            }
        }
        return handle;
    }

    // Keep scaledObj ~ 1.0 when objectiveVal < maxAbsCoeff (so GLOP's feastol cannot violate
    // tight Stage 1 locks) while capping max row coefficient at <= 1e4.
    const double rowScale = (allPositiveNonNeg && objectiveVal > 1e-12 && objectiveVal < maxAbsCoeff)
        ? std::max(objectiveVal, maxAbsCoeff * 1e-4)
        : maxAbsCoeff;
    const double scaledObj = objectiveVal / rowScale;
    const double scaledTol = std::max(absTol, relTol * std::abs(scaledObj));
    MPConstraint* c = solver.MakeRowConstraint(
        -MPSolver::infinity(),
        scaledObj + scaledTol);
    for (const auto& [var, coeff] : terms) {
        if (var != nullptr && var->ub() > 0.0 && std::isfinite(coeff) && coeff != 0.0) {
            const double sc = coeff / rowScale;
            if (std::abs(sc) > 1e-12) {
                c->SetCoefficient(var, c->GetCoefficient(var) + sc);
            }
        }
    }
    handle.constraint = c;
    handle.objective_val = objectiveVal;
    handle.max_abs_coeff = rowScale;
    handle.relaxed_rel_tol = relTol;
    return handle;
}

double GenerateContext::inputCostWeight(uint32_t resIdx, bool applyPriority) const {
    if (inputCustomWeight[resIdx].has_value()) {
        return std::max(0.0, *inputCustomWeight[resIdx]);
    }
    double prioMult = 1.0;
    if (userInputSpec[resIdx] != nullptr) {
        const GeneratorInputPriority prio = userInputSpec[resIdx]->priority;
        if (prio == GeneratorInputPriority::Free) {
            prioMult = 0.0;
        } else if (applyPriority) {
            prioMult = generatorInputPriorityMultiplier(prio);
        }
    }
    const double wNorm = resourceNormWeight(resIdx) * prioMult;
    // In Strict mode, every available input was explicitly chosen by the user as a factory
    // boundary feedstock, so all listed inputs share fair normalized parity; pack-declared
    // ambient fluids (raw: true, e.g. Water) receive a mild 0.3x factor so they are consumed
    // directly instead of synthesized from H2+O2 without being cheap enough to trigger
    // power-heavy electrolysis over explicitly listed gases.
    if (!req.auto_raw_inputs) {
        return index.isExplicitRaw(resIdx) ? (kStrictExplicitAmbientRawScale * wNorm) : wNorm;
    }
    // In Auto-Raw mode, pack-declared ambient "raw": true resources (e.g. Water, Air) default
    // to a lower weight so the solver avoids building excessive machinery just to save free fluids.
    if (index.isExplicitRaw(resIdx)) {
        return kExplicitAmbientRawScale * wNorm;
    }
    const bool explicitlyListedByUser =
        (userInputSpec[resIdx] != nullptr && userInputSpec[resIdx]->enabled &&
         !userInputSpec[resIdx]->auto_added_raw);
    if (explicitlyListedByUser || !index.isNaturalRaw(resIdx)) {
        // In auto-raw mode, explicitly supplied user inputs (even if also extractable on some
        // planet, e.g. Factorio Sulfuric Acid) and ready intermediates are preferred over
        // mining/crafting upstream from scratch while preserving scale-calibrated recycling.
        return (inputUnlimited[resIdx] ? kReadyIntermediateUnlimitedScale
                                       : kReadyIntermediateCappedScale) * wNorm;
    }
    if (index.packHasExtractors() && index.extractorsOf(resIdx).empty()) {
        return kNonExtractableRawPenalty * wNorm;
    }
    return wNorm;
}

double GenerateContext::worldExtractorOutputWeight(uint32_t resIdx, bool applyPriority) const {
    if (inputCustomWeight[resIdx].has_value()) {
        return std::max(0.0, *inputCustomWeight[resIdx]);
    }
    double prioMult = 1.0;
    if (userInputSpec[resIdx] != nullptr) {
        const GeneratorInputPriority prio = userInputSpec[resIdx]->priority;
        if (prio == GeneratorInputPriority::Free) {
            prioMult = 0.0;
        } else if (applyPriority) {
            prioMult = generatorInputPriorityMultiplier(prio);
        }
    }
    const double wNorm = resourceNormWeight(resIdx) * prioMult;
    if (index.isExplicitRaw(resIdx)) {
        return (req.auto_raw_inputs ? kExplicitAmbientRawScale
                                    : kStrictExplicitAmbientRawScale) * wNorm;
    }
    return wNorm;
}

std::pair<double, double> GenerateContext::sBoundsForSlot(size_t c, bool enforceCoProdFloor) const {
    const uint32_t resIdx = coneResources[c];
    if (isCoProductTargetRes[resIdx]) {
        if (c < coProductUnboundedCapped.size() && coProductUnboundedCapped[c]) {
            return {0.0, 0.0};
        }
        const double lb = (enforceCoProdFloor && c < coProductFloorScaled.size())
            ? coProductFloorScaled[c]
            : 0.0;
        return {lb, MPSolver::infinity()};
    }
    if (isFixedTargetRes[resIdx] && lockFixedTargetExcessZero) {
        return {0.0, 0.0};
    }
    const bool forbidExcessHere =
        isExcessForbiddenForRes(resIdx) && (demandByCone[c] <= 0.0);
    return {0.0, forbidExcessHere ? 0.0 : MPSolver::infinity()};
}

double GenerateContext::maxMassBalanceRelResidual(
    const std::vector<double>& xs,
    const std::vector<double>& us,
    const std::vector<double>& ss) const {
    const size_t numConeRes = coneResources.size();
    double maxRel = 0.0;
    for (size_t c = 0; c < numConeRes; ++c) {
        const double rhs = demandByCone[c] / resScale[c];
        double lhs = us[c] - ss[c];
        double scale = std::max({1.0, std::abs(rhs), std::abs(us[c]), std::abs(ss[c])});
        for (const auto& [k, coeff] : rowNetTerms[c]) {
            const double term = coeff * xs[k];
            lhs += term;
            scale = std::max(scale, std::abs(term));
        }
        const double rel = std::abs(lhs - rhs) / scale;
        if (std::isfinite(rel)) {
            maxRel = std::max(maxRel, rel);
        }
    }
    return maxRel;
}

void GenerateContext::buildAndSolveStageD1(bool reuseBalancedCal) {
    if (!lpModel) {
        lpModel = std::make_unique<LpActiveModel>();
    }
    const double kInf = MPSolver::infinity();
    const size_t coProductTargetCount = targets.size() - fixedTargetCount;

    // Build compact cone resource table
    coneResources.clear();
    if (resToConeSlot.size() != numRes) {
        resToConeSlot.assign(numRes, -1);
    } else {
        std::fill(resToConeSlot.begin(), resToConeSlot.end(), -1);
    }
    auto registerConeRes = [&](uint32_t resIdx) -> uint32_t {
        if (resToConeSlot[resIdx] < 0) {
            resToConeSlot[resIdx] = static_cast<int32_t>(coneResources.size());
            coneResources.push_back(resIdx);
        }
        return static_cast<uint32_t>(resToConeSlot[resIdx]);
    };

    for (const auto& t : targets) {
        registerConeRes(t.res_idx);
    }
    for (const auto& cand : candidates) {
        for (const auto& [resIdx, _] : cand.in_amounts) registerConeRes(resIdx);
        for (const auto& [resIdx, _] : cand.out_amounts) registerConeRes(resIdx);
    }
    std::sort(coneResources.begin(), coneResources.end());
    for (size_t c = 0; c < coneResources.size(); ++c) {
        resToConeSlot[coneResources[c]] = static_cast<int32_t>(c);
    }

    const size_t numConeRes = coneResources.size();
    const size_t numCands = candidates.size();

    // Target demand vector indexed by cone slot
    demandByCone.assign(numConeRes, 0.0);
    for (const auto& t : targets) {
        demandByCone[static_cast<size_t>(resToConeSlot[t.res_idx])] = t.rate_per_s;
    }

    // Determine extractor-only natural raws vs external supply variables u_i
    extractorsByCone.assign(numConeRes, {});
    for (size_t k = 0; k < numCands; ++k) {
        if (!candidates[k].is_extractor && !index.isExtractorRecipe(candidates[k].recipe_idx)) {
            continue;
        }
        for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
            if (amt > kZeroEps) {
                extractorsByCone[static_cast<size_t>(resToConeSlot[resIdx])].push_back(k);
            }
        }
    }

    hasExternalVar.assign(numConeRes, 0);
    for (size_t c = 0; c < numConeRes; ++c) {
        const uint32_t resIdx = coneResources[c];
        const bool useExtractorOnly =
            req.include_extractor_nodes &&
            index.isNaturalRaw(resIdx) &&
            !extractorsByCone[c].empty();
        if (!isCoProductTargetRes[resIdx] && availInput[resIdx] && !useExtractorOnly) {
            hasExternalVar[c] = 1;
        }
    }

    // Per-resource & per-candidate Ruiz equilibration:
    //   x_k = candScale[k] * x'_k,   u_c = resScale[c] * u'_c,   s_c = resScale[c] * s'_c
    // Mass-balance row c becomes:
    //   u'_c + sum_k (net_{c,k} * candScale[k] / resScale[c]) * x'_k - s'_c = D_c / resScale[c]
    // Keeping every row's u'_c / s'_c at +/-1 and every matrix block O(1) eliminates both
    // wide-range primal-tolerance port erasure (e.g. 1 L fuel -> 2.5e10 EU) and GLOP ABNORMAL
    // failures on endgame cones with 1e11+ parallel recipes.
    std::vector<std::vector<std::pair<size_t, double>>> candRawNet(numCands);
    for (size_t k = 0; k < numCands; ++k) {
        const auto& cand = candidates[k];
        std::map<uint32_t, double> net;
        for (const auto& [resIdx, amt] : cand.out_amounts) net[resIdx] += amt;
        for (const auto& [resIdx, amt] : cand.in_amounts) net[resIdx] -= amt;
        candRawNet[k].reserve(net.size());
        for (const auto& [resIdx, coeff] : net) {
            if (std::abs(coeff) <= 1e-12 || !std::isfinite(coeff)) continue;
            candRawNet[k].emplace_back(static_cast<size_t>(resToConeSlot[resIdx]), coeff);
        }
    }

    candScale.assign(numCands, 1.0);
    resScale.assign(numConeRes, 1.0);
    std::vector<double> candColDiv(numCands, 1.0);
    std::vector<double> eqRowMax(numConeRes, 0.0);

    constexpr int kRuizPasses = 4;
    for (int pass = 0; pass < kRuizPasses; ++pass) {
        // Column normalization: max_c |a_{c,k} * candScale[k] / resScale[c]| == 1
        for (size_t k = 0; k < numCands; ++k) {
            double colMax = 0.0;
            for (const auto& [c, coeff] : candRawNet[k]) {
                colMax = std::max(colMax, std::abs(coeff) * candScale[k] / resScale[c]);
            }
            if (candidates[k].is_extractor) {
                for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
                    if (amt > 1e-12) {
                        const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                        colMax = std::max(colMax, amt * candScale[k] / resScale[c]);
                    }
                }
            }
            if (colMax > 1e-30 && std::isfinite(colMax) && std::abs(colMax - 1.0) > 1e-12) {
                candScale[k] = std::clamp(candScale[k] / colMax, 1e-18, 1e18);
                candColDiv[k] = std::clamp(candColDiv[k] * colMax, 1e-18, 1e18);
            }
        }
        // Row normalization: max_k |a_{c,k} * candScale[k] / resScale[c]| == 1
        std::fill(eqRowMax.begin(), eqRowMax.end(), 0.0);
        for (size_t k = 0; k < numCands; ++k) {
            for (const auto& [c, coeff] : candRawNet[k]) {
                eqRowMax[c] = std::max(eqRowMax[c], std::abs(coeff) * candScale[k] / resScale[c]);
            }
        }
        for (size_t c = 0; c < numConeRes; ++c) {
            if (eqRowMax[c] > 1e-30 && std::isfinite(eqRowMax[c])) {
                resScale[c] = std::clamp(resScale[c] * eqRowMax[c], 1e-18, 1e18);
            }
        }
    }

    // Target-anchored uniform scale multiplier: multiplying ALL resScale & candScale by the
    // same positive scalar leaves every matrix entry A'_{c,k} invariant while centering target
    // RHS values D_c / resScale[c] around O(1).
    double logAnchorSum = 0.0;
    size_t anchorCount = 0;
    for (size_t c = 0; c < numConeRes; ++c) {
        if (demandByCone[c] > 0.0 && std::isfinite(demandByCone[c])) {
            logAnchorSum += std::log(demandByCone[c] / resScale[c]);
            ++anchorCount;
        }
    }
    if (anchorCount == 0) {
        for (size_t c = 0; c < numConeRes; ++c) {
            const uint32_t resIdx = coneResources[c];
            if (availInput[resIdx] && !inputUnlimited[resIdx] &&
                inputCap[resIdx] > 0.0 && std::isfinite(inputCap[resIdx])) {
                logAnchorSum += std::log(inputCap[resIdx] / resScale[c]);
                ++anchorCount;
            }
        }
    }
    double globalAnchor = 1.0;
    if (anchorCount > 0) {
        const double a = std::exp(logAnchorSum / static_cast<double>(anchorCount));
        if (std::isfinite(a) && a > 0.0) {
            globalAnchor = std::clamp(a, 1e-18, 1e18);
        }
    }
    for (size_t c = 0; c < numConeRes; ++c) {
        if (eqRowMax[c] <= 1e-30) {
            resScale[c] = (demandByCone[c] > 0.0 && std::isfinite(demandByCone[c]))
                ? std::clamp(demandByCone[c], 1e-18, 1e18)
                : globalAnchor;
        } else {
            resScale[c] = std::clamp(resScale[c] * globalAnchor, 1e-18, 1e18);
        }
    }
    double minColDivPreAnchor = std::numeric_limits<double>::infinity();
    double maxColDivPreAnchor = 0.0;
    for (size_t k = 0; k < numCands; ++k) {
        minColDivPreAnchor = std::min(minColDivPreAnchor, candColDiv[k]);
        maxColDivPreAnchor = std::max(maxColDivPreAnchor, candColDiv[k]);
        candScale[k] = std::clamp(candScale[k] * globalAnchor, 1e-18, 1e18);
    }

    rowNetTerms.assign(numConeRes, {});
    for (size_t k = 0; k < numCands; ++k) {
        for (const auto& [c, coeff] : candRawNet[k]) {
            const double scaledCoeff = coeff * (candScale[k] / resScale[c]);
            if (std::abs(scaledCoeff) > 1e-15 && std::isfinite(scaledCoeff)) {
                rowNetTerms[c].emplace_back(k, scaledCoeff);
            }
        }
    }

    if (result.cone_trace.has_value()) {
        result.cone_trace->lp_row_count = numConeRes;
        result.cone_trace->lp_col_count = numCands;
        // Report post-equilibration max row entry (<= 1.0) and pre-anchor column divisor magnitude
        // (1 / candScale_pre_anchor[k]) for numerical conditioning telemetry.
        double minRowMax = std::numeric_limits<double>::infinity();
        double maxRowMax = 0.0;
        for (size_t c = 0; c < numConeRes; ++c) {
            double rm = 1.0;
            for (const auto& [_, sc] : rowNetTerms[c]) {
                rm = std::max(rm, std::abs(sc));
            }
            minRowMax = std::min(minRowMax, rm);
            maxRowMax = std::max(maxRowMax, rm);
        }
        result.cone_trace->lp_min_row_scale = std::isfinite(minRowMax) ? minRowMax : 1.0;
        result.cone_trace->lp_max_row_scale = (maxRowMax > 0.0) ? maxRowMax : 1.0;
        if (!candScale.empty()) {
            result.cone_trace->lp_min_col_scale = std::isfinite(minColDivPreAnchor) ? minColDivPreAnchor : 1.0;
            result.cone_trace->lp_max_col_scale = (maxColDivPreAnchor > 0.0) ? maxColDivPreAnchor : 1.0;
        }
    }

    auto& solver = lpModel->solver;
    auto& xVars = lpModel->xVars;
    auto& uVars = lpModel->uVars;
    auto& sVars = lpModel->sVars;
    auto& finiteExtCapRows = lpModel->finiteExtCapRows;
    auto& stage1Terms = lpModel->stage1Terms;
    auto& stage2Terms = lpModel->stage2Terms;
    auto& termsPars = lpModel->termsPars;

    solver = createGlopSolver("ProductionGenerator");

    xVars.assign(numCands, nullptr);
    for (size_t k = 0; k < numCands; ++k) {
        const double ub = (strictPerpetualBanRecs.count(candidates[k].recipe_idx) > 0) ? 0.0 : kInf;
        xVars[k] = solver->MakeNumVar(0.0, ub, "x_" + std::to_string(k));
    }

    uVars.assign(numConeRes, nullptr);
    sVars.assign(numConeRes, nullptr);
    finiteExtCapRows.clear();
    if (coProductFloorScaled.size() != numConeRes) {
        coProductFloorScaled.assign(numConeRes, 0.0);
    }
    for (size_t c = 0; c < numConeRes; ++c) {
        const uint32_t resIdx = coneResources[c];
        if (hasExternalVar[c]) {
            const double ub = inputUnlimited[resIdx] ? kInf : (inputCap[resIdx] / resScale[c]);
            uVars[c] = solver->MakeNumVar(0.0, ub, "u_" + std::to_string(c));
        }
        const auto [sLb, sUb] = sBoundsForSlot(c, coProductHarvestLocked);
        sVars[c] = solver->MakeNumVar(sLb, sUb, "s_" + std::to_string(c));
    }

    // Mass-balance equalities: u'_c + sum_k A'_{c,k} * x'_k - s'_c = D_c / resScale[c]
    for (size_t c = 0; c < numConeRes; ++c) {
        const double rhs = demandByCone[c] / resScale[c];
        MPConstraint* row = solver->MakeRowConstraint(rhs, rhs);
        if (uVars[c] != nullptr) {
            row->SetCoefficient(uVars[c], 1.0);
        }
        for (const auto& [k, coeff] : rowNetTerms[c]) {
            row->SetCoefficient(xVars[k], coeff);
        }
        row->SetCoefficient(sVars[c], -1.0);
    }

    // Extractor cap coupling: u'_c + sum_{k in ext(c)} (a_out * candScale[k] / resScale[c]) * x'_k <= U_c / resScale[c]
    for (size_t c = 0; c < numConeRes; ++c) {
        if (extractorsByCone[c].empty()) continue;
        const uint32_t resIdx = coneResources[c];
        if (inputUnlimited[resIdx]) continue;
        double maxCoeff = 1.0;
        for (size_t k : extractorsByCone[c]) {
            auto it = candidates[k].out_amounts.find(resIdx);
            if (it != candidates[k].out_amounts.end()) {
                maxCoeff = std::max(maxCoeff, (it->second * candScale[k]) / resScale[c]);
            }
        }
        const double invScale = 1.0 / maxCoeff;
        const double rhs = (inputCap[resIdx] / resScale[c]) * invScale;
        MPConstraint* capRow = solver->MakeRowConstraint(-kInf, rhs);
        finiteExtCapRows.push_back(capRow);
        if (uVars[c] != nullptr) {
            capRow->SetCoefficient(uVars[c], invScale);
        }
        for (size_t k : extractorsByCone[c]) {
            auto it = candidates[k].out_amounts.find(resIdx);
            if (it != candidates[k].out_amounts.end() && it->second > kZeroEps) {
                capRow->SetCoefficient(xVars[k], ((it->second * candScale[k]) / resScale[c]) * invScale);
            }
        }
    }

    // Build non-negative linear cost vectors in physical rate units (/s):
    //   cost.u[c] * u'_c = physWeight_u * u_c,  cost.x[k] * x'_k = physWeight_x * x_k.
    costRaw = LinearCost(numCands, numConeRes);
    LinearCost costRawAnchor(numCands, numConeRes);
    bool hasNonFreePriorityShift = false;
    costMach = LinearCost(numCands, numConeRes);
    costPower = LinearCost(numCands, numConeRes);
    costMetric = LinearCost(numCands, numConeRes);
    costByp = LinearCost(numCands, numConeRes);
    costPars = LinearCost(numCands, numConeRes);
    costOrphanRaw = LinearCost(numCands, numConeRes);
    if (!reuseBalancedCal || !hasCachedBalancedCal) {
        balancedMachAlpha = 0.03;
        balancedPowerAlpha = 0.0;
        balancedPStar = 0.0;
    }
    bool hasAnyOrphanRawVar = false;

    // Compute median reference scales for costPars so extreme unused candScale/resScale outliers
    // cannot crush active tie-break coefficients below GLOP's dual tolerance.
    std::vector<double> posResPars;
    posResPars.reserve(numConeRes);
    for (size_t c = 0; c < numConeRes; ++c) {
        const double v = resourceNormWeight(coneResources[c]) * resScale[c];
        if (v > 0.0 && std::isfinite(v)) posResPars.push_back(v);
    }
    double refResPars = 1.0;
    if (!posResPars.empty()) {
        const size_t mid = posResPars.size() / 2;
        std::nth_element(posResPars.begin(), posResPars.begin() + static_cast<std::ptrdiff_t>(mid), posResPars.end());
        refResPars = std::max(1e-30, posResPars[mid]);
    }

    for (size_t c = 0; c < numConeRes; ++c) {
        const uint32_t resIdx = coneResources[c];
        const double wNorm = resourceNormWeight(resIdx);
        const double wIn = inputCostWeight(resIdx);
        const double wInAnchor = inputCostWeight(resIdx, /*applyPriority=*/false);
        if (std::abs(wIn - wInAnchor) > 0.0) {
            hasNonFreePriorityShift = true;
        }

        if (uVars[c] != nullptr) {
            if (wIn > 0.0) {
                costRaw.u[c] += wIn * resScale[c];
            }
            if (wInAnchor > 0.0) {
                costRawAnchor.u[c] += wInAnchor * resScale[c];
            }
            if (isOrphanNonExtractableRaw(resIdx)) {
                costOrphanRaw.u[c] = wNorm * resScale[c];
                hasAnyOrphanRawVar = true;
            }
            costPars.u[c] += std::clamp(1e-5 * (wNorm * resScale[c]) / refResPars, 1e-6, 1e-1);
        }
        if (sVars[c] != nullptr && sVars[c]->ub() > 0.0 && !isCoProductTargetRes[resIdx]) {
            costByp.s[c] += wNorm * resScale[c];
            costPars.s[c] += std::clamp(1e-4 * (wNorm * resScale[c]) / refResPars, 1e-5, 1.0);
        }
    }

    const std::string& metricId = req.objective_metric_id;
    std::vector<double> rawXPars(numCands, 0.0);
    std::vector<double> posXPars;
    posXPars.reserve(numCands);
    candPrefPenalty.assign(numCands, 0.0);
    candMaxPortAmt.assign(numCands, 1.0);
    candMachFactor.assign(numCands, 1.0);
    for (size_t k = 0; k < numCands; ++k) {
        const auto& cand = candidates[k];
        const double prefFactor = cand.is_preferred_machine ? 0.5 : 1.0;
        const double altPenalty = cand.is_alternate ? 0.01 : 0.0;
        candPrefPenalty[k] = 0.05 * prefFactor + altPenalty;
        const double rp = (cand.craft_time_s + candPrefPenalty[k]) * candScale[k];
        rawXPars[k] = rp;
        if (rp > 0.0 && std::isfinite(rp)) posXPars.push_back(rp);
        double maxAmt = 1.0;
        for (const auto& [_, amt] : cand.in_amounts) maxAmt = std::max(maxAmt, amt);
        for (const auto& [_, amt] : cand.out_amounts) maxAmt = std::max(maxAmt, amt);
        candMaxPortAmt[k] = maxAmt;
        candMachFactor[k] = cand.craft_time_s * candScale[k];
    }
    double refXPars = 1.0;
    if (!posXPars.empty()) {
        const size_t mid = posXPars.size() / 2;
        std::nth_element(posXPars.begin(), posXPars.begin() + static_cast<std::ptrdiff_t>(mid), posXPars.end());
        refXPars = std::max(1e-30, posXPars[mid]);
    }

    uint32_t metricIdx = UINT32_MAX;
    if (!metricId.empty()) {
        if (auto mit = pkg->metric_index.find(metricId); mit != pkg->metric_index.end()) {
            metricIdx = static_cast<uint32_t>(mit->second);
        }
    }
    uint32_t balancedPowerMetricIdx = UINT32_MAX;
    if (balancedPowerMetricId.has_value()) {
        if (auto pit = pkg->metric_index.find(*balancedPowerMetricId); pit != pkg->metric_index.end()) {
            balancedPowerMetricIdx = static_cast<uint32_t>(pit->second);
        }
    }

    for (size_t k = 0; k < numCands; ++k) {
        const auto& cand = candidates[k];
        costMach.x[k] += candMachFactor[k];

        if (cand.is_extractor || index.isExtractorRecipe(cand.recipe_idx)) {
            double extRawCost = 0.0;
            double extRawAnchor = 0.0;
            for (const auto& [resIdx, amt] : cand.out_amounts) {
                if (index.isRateInvariant(resIdx)) continue;
                const double w = inputCostWeight(resIdx);
                const double wA = inputCostWeight(resIdx, /*applyPriority=*/false);
                if (std::abs(w - wA) > 0.0) hasNonFreePriorityShift = true;
                extRawCost += w * amt;
                extRawAnchor += wA * amt;
            }
            if (extRawCost > 0.0) {
                costRaw.x[k] += extRawCost * candScale[k];
            }
            if (extRawAnchor > 0.0) {
                costRawAnchor.x[k] += extRawAnchor * candScale[k];
            }
        } else if (index.isStrictWorldExtractor(cand.recipe_idx)) {
            // Catalyzed world extractors (in: [] + non-energy extra_ports inputs like crop farms or
            // drilling-fluid ore drills) draw bulk mass from the world; price their outputs at full
            // raw parity with pure extractors and natural raws so they cannot undercut natural raws
            // or trigger zero-raw ambient-Water synthesis loops in Auto-Raw mode.
            constexpr double kCatalyzedWorldExtractorRawScale = 1.0;
            double extRawCost = 0.0;
            double extRawAnchor = 0.0;
            for (const auto& [resIdx, amt] : cand.out_amounts) {
                if (index.isRateInvariant(resIdx)) continue;
                const double w = worldExtractorOutputWeight(resIdx);
                const double wA = worldExtractorOutputWeight(resIdx, /*applyPriority=*/false);
                if (std::abs(w - wA) > 0.0) hasNonFreePriorityShift = true;
                extRawCost += w * amt;
                extRawAnchor += wA * amt;
            }
            if (extRawCost > 0.0) {
                costRaw.x[k] += kCatalyzedWorldExtractorRawScale * extRawCost * candScale[k];
            }
            if (extRawAnchor > 0.0) {
                costRawAnchor.x[k] += kCatalyzedWorldExtractorRawScale * extRawAnchor * candScale[k];
            }
        }

        if (metricIdx != UINT32_MAX) {
            auto mit = cand.metric_per_craft.find(metricIdx);
            if (mit != cand.metric_per_craft.end() && mit->second > 0.0) {
                costMetric.x[k] += mit->second * candScale[k];
            }
        }
        if (balancedPowerMetricIdx != UINT32_MAX) {
            auto pit = cand.metric_per_craft.find(balancedPowerMetricIdx);
            if (pit != cand.metric_per_craft.end() && pit->second > 0.0) {
                costPower.x[k] += pit->second * candScale[k];
            }
        }

        if (cand.is_disposal) {
            double sinkCost = 0.0;
            for (const auto& [resIdx, amt] : cand.in_amounts) {
                sinkCost += resourceNormWeight(resIdx) * amt;
            }
            if (sinkCost > 0.0) {
                costByp.x[k] += kDisposalSinkBypWeight * sinkCost * candScale[k];
            }
        }

        if (rawXPars[k] > 0.0 && std::isfinite(rawXPars[k])) {
            costPars.x[k] += std::clamp(rawXPars[k] / refXPars, 1e-5, 1e4);
        }
    }

    // When a pack models power exclusively as a rate_invariant resource (e.g. GTNH
    // power_mode=resource or Mindustry Erekir power_mode=resource) so the linear "power" metric
    // is disabled, populate costPower from positive rate_invariant input ports so Balanced
    // calibration, MILP, and Stage 3c right-sizing remain power-aware.
    if (costPower.empty()) {
        for (size_t k = 0; k < numCands; ++k) {
            double energyInPerCraft = 0.0;
            for (const auto& [resIdx, amt] : candidates[k].in_amounts) {
                if (index.isRateInvariant(resIdx) && amt > 0.0 && std::isfinite(amt)) {
                    energyInPerCraft += amt;
                }
            }
            if (energyInPerCraft > 0.0) {
                costPower.x[k] += energyInPerCraft * candScale[k];
            }
        }
    }

    isDiscretePrimary =
        (req.objective == GeneratorObjectiveKind::MinimizeMachines ||
         req.objective == GeneratorObjectiveKind::MinimizeNodes);

    costPrimary = LinearCost(numCands, numConeRes);
    switch (req.objective) {
        case GeneratorObjectiveKind::Balanced:
        case GeneratorObjectiveKind::MinimizeRawInputs:
            costPrimary = costRaw;
            break;
        case GeneratorObjectiveKind::MinimizeMachines:
        case GeneratorObjectiveKind::MinimizeNodes:
            costPrimary = costMach;
            break;
        case GeneratorObjectiveKind::MinimizeMetric:
            costPrimary = costMetric;
            break;
        case GeneratorObjectiveKind::MinimizeByproducts:
            costPrimary = costByp;
            break;
        case GeneratorObjectiveKind::CustomWeighted: {
            costPrimary.addScaled(costRaw, std::max(0.0, req.weights.raw_input_weight));
            costPrimary.addScaled(costMach, std::max(0.0, req.weights.machine_weight));
            costPrimary.addScaled(costMetric, std::max(0.0, req.weights.metric_weight));
            costPrimary.addScaled(costByp, std::max(0.0, req.weights.byproduct_weight));
            if (costPrimary.empty()) {
                costPrimary = costPars;
            }
            break;
        }
    }

    isStrictByproductStage1 =
        (req.byproduct_policy == GeneratorByproductPolicy::MinimizeStrict &&
         req.objective != GeneratorObjectiveKind::MinimizeByproducts &&
         req.objective != GeneratorObjectiveKind::CustomWeighted);
    customIncludesByproducts =
        (req.objective == GeneratorObjectiveKind::CustomWeighted &&
         req.weights.byproduct_weight > 0.0);

    // Order lexicographic LP stages (Stage 1 -> Stage 2 -> Stage 3)
    costStage1 = LinearCost(numCands, numConeRes);
    costStage2 = LinearCost(numCands, numConeRes);
    if (req.objective == GeneratorObjectiveKind::MinimizeByproducts) {
        costStage1 = costByp;
        costStage2 = costRaw;
    } else if (isStrictByproductStage1) {
        costStage1 = costByp;
        costStage2 = costPrimary;
    } else if (customIncludesByproducts) {
        costStage1 = costPrimary;
        // Stage 2 skipped when byproduct weight is already part of CustomWeighted Stage 1
    } else {
        costStage1 = costPrimary;
        costStage2 = costByp;
    }

    stage1Terms = bindLinearCost(costStage1, xVars, uVars, sVars);
    stage2Terms = bindLinearCost(costStage2, xVars, uVars, sVars);
    termsPars = bindLinearCost(costPars, xVars, uVars, sVars);

    // Stage 0 (Orphan Non-Extractable Raw Guard):
    // Under non-raw objectives (MinimizeNodes, MinimizeMetric/Power, MinimizeMachines,
    // MinimizeByproducts, or CustomWeighted without raw weight), minimize implicit orphan
    // non-extractable raw inputs first so uncraftable pack artifacts (e.g. Plastic Fuel Can)
    // never shortcut genuine extractable production chains while remaining feasible when no
    // extractable path exists.
    useOrphanRawGuard =
        hasAnyOrphanRawVar &&
        (req.objective != GeneratorObjectiveKind::MinimizeRawInputs) &&
        !(req.objective == GeneratorObjectiveKind::CustomWeighted &&
          req.weights.raw_input_weight > 0.0);
    orphanGuardActive = false;
    orphanMinObj = 0.0;
    orphanZeroLocked.assign(numConeRes, 0);
    rcOrphan = CapturedReducedCosts{};

    stage1Obj = 0.0;
    stage1MaxCoeff = 1.0;
    stage1Status = static_cast<int>(MPSolver::NOT_SOLVED);

    if (useOrphanRawGuard) {
        const LpTerms orphanTerms = bindLinearCost(costOrphanRaw, xVars, uVars, sVars);
        if (!orphanTerms.empty()) {
            double orphanMaxCoeff = 1.0;
            const MPSolver::ResultStatus st0 =
                solveMinimizeStage(*solver, orphanTerms, orphanMinObj, &orphanMaxCoeff,
                                   /*allowFeasTolRelaxOnInfeasible=*/false, /*maxTotalMs=*/0,
                                   /*forceFreshBasis=*/false, /*outUsedRelaxedFeasTol=*/nullptr,
                                   &glopRetryHint);
            if (st0 == MPSolver::INFEASIBLE) {
                stage1Status = static_cast<int>(MPSolver::INFEASIBLE);
            } else if (st0 == MPSolver::OPTIMAL) {
                orphanGuardActive = true;
                if (orphanMinObj <= kScaledZeroEps) {
                    rcOrphan = captureUnscaledReducedCosts(xVars, uVars, sVars, orphanMaxCoeff, orphanMinObj);
                }
                // Forbid only orphan non-extractable raws that Stage 0 proved are unnecessary (u == 0).
                // Never cap the rate of an unavoidable non-extractable raw (u > 0), so objectives like
                // MinimizeMachines / MinimizeMetric stay free to optimize over required raws.
                // Read all solution_value()s BEFORE calling SetUB(0.0) so OR-Tools never warns about
                // querying a modified model.
                for (size_t c = 0; c < numConeRes; ++c) {
                    if (costOrphanRaw.u[c] > 0.0 && uVars[c] != nullptr) {
                        const double uv = uVars[c]->solution_value();
                        if (!std::isfinite(uv) || std::abs(uv) <= kScaledZeroEps) {
                            orphanZeroLocked[c] = 1;
                        }
                    }
                }
                for (size_t c = 0; c < numConeRes; ++c) {
                    if (orphanZeroLocked[c] && uVars[c] != nullptr) {
                        uVars[c]->SetUB(0.0);
                    }
                }
            }
        }
    }

    // Stage 0b (Balanced Objective Scale Calibration):
    // Lexicographic dual-anchor calibration so `costBalanced = costRaw + alpha_m * costMach + alpha_p * costPower`
    // is invariant to target rate scaling, pack unit scales, extreme unused outlier recipes (e.g. 7550s fish
    // spoilage distorting maxAbsCoeff), and degenerate zero-power / huge-water exploits:
    //   1. Pure min-machine probe -> mStar, then lock costMach <= mStar*(1+1e-5) and minimize costRaw -> rAtMStar
    //      (exact lexicographic tie-break with zero maxAbsCoeff outlier corruption).
    //   2. Bounded min-power probe (with costRaw <= 2*rAtMStar and costMach <= 10*mStar, relaxed immediately
    //      after) -> practical un-overclocked base power pStar.
    //   3. alpha_m = 0.025 * (rRef / mStar), alpha_p = 0.04 * (rRef / pStar): rejects gratuitous 4x-power
    // Regime B (Input-Capped Auto-Only Co-Product Maximization):
    // When there are zero Fixed targets and one or more CoProduct targets with finite input caps,
    // verify boundedness of each co-product (zeroing all finite caps), cap any unbounded
    // co-products to 0, maximize total normalized co-product output, and lock a 99.99% floor
    // before Stage 0b Balanced calibration and Stage 1 cost minimization.
    autoOnlyFailedUnbounded = false;
    if (fixedTargetCount == 0 && coProductTargetCount > 0 &&
        stage1Status != static_cast<int>(MPSolver::INFEASIBLE)) {
        coProductFloorScaled.assign(numConeRes, 0.0);
        coProductUnboundedCapped.assign(numConeRes, 0);
        coProductHarvestLocked = false;

        std::vector<std::pair<MPVariable*, double>> savedFinUVars;
        for (size_t c = 0; c < numConeRes; ++c) {
            const uint32_t resIdx = coneResources[c];
            if (uVars[c] != nullptr && !inputUnlimited[resIdx] && uVars[c]->ub() > 0.0) {
                savedFinUVars.emplace_back(uVars[c], uVars[c]->ub());
                uVars[c]->SetUB(0.0);
            }
        }
        std::vector<std::pair<MPConstraint*, double>> savedFinCapRows;
        for (MPConstraint* cr : finiteExtCapRows) {
            if (cr != nullptr) {
                savedFinCapRows.emplace_back(cr, cr->ub());
                cr->SetUB(0.0);
            }
        }

        std::vector<size_t> boundedSlots;
        std::vector<size_t> unboundedSlots;
        for (size_t c = 0; c < numConeRes; ++c) {
            if (!isCoProductTargetRes[coneResources[c]] || sVars[c] == nullptr) continue;
            sVars[c]->SetBounds(0.0, 1.0);
            auto* bObj = solver->MutableObjective();
            bObj->Clear();
            bObj->SetCoefficient(sVars[c], 1.0);
            bObj->SetOptimizationDirection(true);
            const MPSolver::ResultStatus bSt = solveGlopWithRetry(
                *solver, /*allowFeasTolRelaxOnInfeasible=*/false, /*allNonNegativeBounded=*/false,
                /*maxTotalMs=*/0, /*forceFreshBasis=*/false, /*outUsedRelaxedFeasTol=*/nullptr,
                &glopRetryHint);
            const bool isBounded =
                (bSt == MPSolver::OPTIMAL && std::isfinite(bObj->Value()) && bObj->Value() <= 1e-7);
            sVars[c]->SetBounds(0.0, kInf);
            if (isBounded) {
                boundedSlots.push_back(c);
            } else {
                unboundedSlots.push_back(c);
            }
        }

        for (const auto& [uv, prevUb] : savedFinUVars) uv->SetUB(prevUb);
        for (const auto& [cr, prevUb] : savedFinCapRows) cr->SetUB(prevUb);

        if (boundedSlots.empty()) {
            autoOnlyFailedUnbounded = true;
            stage1Status = static_cast<int>(MPSolver::NOT_SOLVED);
            return;
        }
        for (size_t c : unboundedSlots) {
            coProductUnboundedCapped[c] = 1;
            if (sVars[c] != nullptr) sVars[c]->SetBounds(0.0, 0.0);
        }

        auto* mObj = solver->MutableObjective();
        mObj->Clear();
        double maxWCoeff = 0.0;
        for (size_t c : boundedSlots) {
            const double w = resourceNormWeight(coneResources[c]) * resScale[c];
            maxWCoeff = std::max(maxWCoeff, w);
        }
        const double invMaxW = (maxWCoeff > 0.0) ? (1.0 / maxWCoeff) : 1.0;
        for (size_t c : boundedSlots) {
            const double w = resourceNormWeight(coneResources[c]) * resScale[c] * invMaxW;
            mObj->SetCoefficient(sVars[c], w);
        }
        mObj->SetOptimizationDirection(true);
        const MPSolver::ResultStatus maxSt = solveGlopWithRetry(
            *solver, /*allowFeasTolRelaxOnInfeasible=*/false, /*allNonNegativeBounded=*/false,
            /*maxTotalMs=*/0, /*forceFreshBasis=*/false, /*outUsedRelaxedFeasTol=*/nullptr,
            &glopRetryHint);
        if (maxSt == MPSolver::INFEASIBLE) {
            stage1Status = static_cast<int>(MPSolver::INFEASIBLE);
            return;
        }
        if (maxSt == MPSolver::OPTIMAL) {
            for (size_t c : boundedSlots) {
                const double sv = sVars[c]->solution_value();
                if (std::isfinite(sv) && sv > kScaledZeroEps) {
                    coProductFloorScaled[c] = sv * (1.0 - 1e-6);
                }
            }
            for (size_t c : boundedSlots) {
                if (coProductFloorScaled[c] > 0.0) {
                    sVars[c]->SetLB(coProductFloorScaled[c]);
                }
            }
            coProductHarvestLocked = true;
        } else {
            autoOnlyFailedUnbounded = true;
            stage1Status = static_cast<int>(maxSt);
            return;
        }
    }

    //      overclocking and huge slow zero-raw exploits while preserving genuine recycling loops.
    if (req.objective == GeneratorObjectiveKind::Balanced &&
        stage1Status != static_cast<int>(MPSolver::INFEASIBLE)) {
        if (reuseBalancedCal && hasCachedBalancedCal) {
            costPrimary = costRaw;
            const double maxBalancedTerm = 1e6 * cachedRefBalObj;
            if (balancedMachAlpha > 0.0) {
                for (size_t k = 0; k < numCands; ++k) {
                    if (costMach.x[k] > 0.0 && std::isfinite(costMach.x[k])) {
                        costPrimary.x[k] += std::min(costMach.x[k] * balancedMachAlpha, maxBalancedTerm);
                    }
                }
            }
            if (balancedPowerAlpha > 0.0) {
                for (size_t k = 0; k < numCands; ++k) {
                    if (costPower.x[k] > 0.0 && std::isfinite(costPower.x[k])) {
                        costPrimary.x[k] += std::min(costPower.x[k] * balancedPowerAlpha, maxBalancedTerm);
                    }
                }
            }
            if (isStrictByproductStage1) {
                costStage2 = costPrimary;
                stage2Terms = bindLinearCost(costStage2, xVars, uVars, sVars);
            } else {
                costStage1 = costPrimary;
                stage1Terms = bindLinearCost(costStage1, xVars, uVars, sVars);
            }
        } else {
            calActiveRecs.clear();
            auto readCalVal = [](const MPVariable* v) -> double {
                if (v == nullptr) return 0.0;
                const double val = v->solution_value();
                return (std::isfinite(val) && val > kScaledZeroEps) ? val : 0.0;
            };
            auto evalCurrentSolution = [&](double& outRaw, double& outMach, double& outPwr,
                                           double* outRawAnchor = nullptr,
                                           std::unordered_set<uint32_t>* outRecs = nullptr) {
                std::vector<double> xCal(numCands, 0.0);
                std::vector<double> uCal(numConeRes, 0.0);
                std::vector<double> sCal(numConeRes, 0.0);
                for (size_t k = 0; k < numCands; ++k) {
                    xCal[k] = readCalVal(xVars[k]);
                    if (outRecs != nullptr && xCal[k] > kScaledZeroEps) {
                        outRecs->insert(candidates[k].recipe_idx);
                    }
                }
                for (size_t c = 0; c < numConeRes; ++c) {
                    uCal[c] = readCalVal(uVars[c]);
                    sCal[c] = readCalVal(sVars[c]);
                }
                outRaw = costRaw.evaluate(xCal, uCal, sCal);
                if (outRawAnchor != nullptr) {
                    *outRawAnchor = hasNonFreePriorityShift ? costRawAnchor.evaluate(xCal, uCal, sCal) : outRaw;
                }
                outMach = costMach.evaluate(xCal, uCal, sCal);
                outPwr = costPower.empty() ? 0.0 : costPower.evaluate(xCal, uCal, sCal);
            };
            auto addTempUpperRow = [&](const LinearCost& lc, double ub) -> MPConstraint* {
                double maxAbs = 0.0;
                bool allNonNeg = true;
                for (size_t k = 0; k < numCands; ++k) {
                    if (xVars[k] != nullptr && xVars[k]->ub() > 0.0 && std::isfinite(lc.x[k]) && lc.x[k] != 0.0) {
                        maxAbs = std::max(maxAbs, std::abs(lc.x[k]));
                        if (lc.x[k] < 0.0 || xVars[k]->lb() < 0.0) allNonNeg = false;
                    }
                }
                for (size_t c = 0; c < numConeRes; ++c) {
                    if (uVars[c] != nullptr && uVars[c]->ub() > 0.0 && std::isfinite(lc.u[c]) && lc.u[c] != 0.0) {
                        maxAbs = std::max(maxAbs, std::abs(lc.u[c]));
                        if (lc.u[c] < 0.0 || uVars[c]->lb() < 0.0) allNonNeg = false;
                    }
                    if (sVars[c] != nullptr && sVars[c]->ub() > 0.0 && std::isfinite(lc.s[c]) && lc.s[c] != 0.0) {
                        maxAbs = std::max(maxAbs, std::abs(lc.s[c]));
                        if (lc.s[c] < 0.0 || sVars[c]->lb() < 0.0) allNonNeg = false;
                    }
                }
                if (maxAbs <= 0.0 || !std::isfinite(ub)) return nullptr;
                const bool useUbAnchor = (allNonNeg && ub > 1e-12);
                const double scale = useUbAnchor ? ub : std::max(1e-30, maxAbs);
                const double scaledUb = useUbAnchor ? 1.0 : (ub / scale);
                MPConstraint* row = solver->MakeRowConstraint(-kInf, scaledUb);
                constexpr double kMinScaledCoeff = 1e-12;
                constexpr double kMaxScaledCoeff = 1e6;
                auto addCoeff = [&](MPVariable* var, double rawCoeff) {
                    if (var == nullptr || var->ub() <= 0.0 || !std::isfinite(rawCoeff) || rawCoeff == 0.0) return;
                    double sc = rawCoeff / scale;
                    if (useUbAnchor && sc > kMaxScaledCoeff) sc = kMaxScaledCoeff;
                    if (std::abs(sc) > kMinScaledCoeff) row->SetCoefficient(var, sc);
                };
                for (size_t k = 0; k < numCands; ++k) addCoeff(xVars[k], lc.x[k]);
                for (size_t c = 0; c < numConeRes; ++c) {
                    addCoeff(uVars[c], lc.u[c]);
                    addCoeff(sVars[c], lc.s[c]);
                }
                return row;
            };

            const double rawMaxC = costRaw.maxAbsCoeff();

            // Probe 1a: Pure min-machine baseline -> exact mStar (immune to outlier recipe craft times)
            const LpTerms pureMachTerms = bindLinearCost(costMach, xVars, uVars, sVars);
            double calMachObj = 0.0;
            const MPSolver::ResultStatus stCalMach = solveMinimizeStage(
                *solver, pureMachTerms, calMachObj, nullptr,
                /*allowFeasTolRelaxOnInfeasible=*/false, /*maxTotalMs=*/0,
                /*forceFreshBasis=*/false, /*outUsedRelaxedFeasTol=*/nullptr, &glopRetryHint);
            if (stCalMach == MPSolver::INFEASIBLE) {
                stage1Status = static_cast<int>(MPSolver::INFEASIBLE);
            } else {
                double mStar = 0.0;
                double rAtMStar = 0.0;
                double rAnchorAtMStar = 0.0;
                double pAtMStar = 0.0;
                std::unordered_set<uint32_t> probe1Recs;
                if (stCalMach == MPSolver::OPTIMAL) {
                    evalCurrentSolution(rAtMStar, mStar, pAtMStar, &rAnchorAtMStar, &probe1Recs);

                    // Probe 1b: Optional lexicographic tie-break of costRaw on the min-machine face.
                    // Run with a fresh basis and tight wall-clock cap so degenerate giant cones fall
                    // back promptly to Probe 1a's verified values instead of stalling.
                    if (rawMaxC > 1e-30 && mStar > 1e-12) {
                        MPConstraint* lockMachRow = addTempUpperRow(costMach, mStar * (1.0 + 1e-5) + 1e-9);
                        const LpTerms pureRawTerms = bindLinearCost(costRaw, xVars, uVars, sVars);
                        double tbRawObj = 0.0;
                        if (solveMinimizeStage(
                                *solver, pureRawTerms, tbRawObj, nullptr,
                                /*allowFeasTolRelaxOnInfeasible=*/false,
                                /*maxTotalMs=*/500,
                                /*forceFreshBasis=*/true,
                                /*outUsedRelaxedFeasTol=*/nullptr,
                                &glopRetryHint) == MPSolver::OPTIMAL) {
                            double rTmp = 0.0, mCheck = 0.0, pTmp = 0.0, rAnchorTmp = 0.0;
                            std::unordered_set<uint32_t> probe1bRecs;
                            evalCurrentSolution(rTmp, mCheck, pTmp, &rAnchorTmp, &probe1bRecs);
                            if (mCheck <= mStar * (1.0 + 1e-3) + 1e-6) {
                                rAtMStar = rTmp;
                                pAtMStar = pTmp;
                                rAnchorAtMStar = rAnchorTmp;
                                probe1Recs = std::move(probe1bRecs);
                            }
                        }
                        if (lockMachRow != nullptr) {
                            lockMachRow->Clear();
                            lockMachRow->SetBounds(-kInf, kInf);
                        }
                    }
                }
                calActiveRecs = std::move(probe1Recs);

                // Probe 2: Bounded min-power baseline (prevents 1e6 L/s water or 1000-machine 0-EU exploits)
                double pStar = pAtMStar;
                double rAtPStar = 0.0;
                double rAnchorAtPStar = 0.0;
                if (!costPower.empty()) {
                    MPConstraint* guardRawRow = nullptr;
                    MPConstraint* guardMachRow = nullptr;
                    if (rawMaxC > 1e-30 && rAtMStar > 1e-12) {
                        guardRawRow = addTempUpperRow(costRaw, std::max(1e-6, 2.0 * rAtMStar));
                    }
                    if (mStar > 1e-12) {
                        guardMachRow = addTempUpperRow(costMach, std::max(1e-6, 10.0 * mStar));
                    }

                    LinearCost cappedProbePower = costPower;
                    if (pAtMStar > 1e-12) {
                        const double probePowerCap = 1e6 * std::max(1.0, pAtMStar);
                        for (double& c : cappedProbePower.x) {
                            if (c > probePowerCap) c = probePowerCap;
                        }
                    }
                    const LpTerms purePwrTerms = bindLinearCost(cappedProbePower, xVars, uVars, sVars);
                    double calPwrObj = 0.0;
                    const MPSolver::ResultStatus stCalPwr = solveMinimizeStage(
                        *solver, purePwrTerms, calPwrObj, nullptr,
                        /*allowFeasTolRelaxOnInfeasible=*/true, /*maxTotalMs=*/0,
                        /*forceFreshBasis=*/false, /*outUsedRelaxedFeasTol=*/nullptr, &glopRetryHint);
                    if (stCalPwr == MPSolver::OPTIMAL) {
                        double rTmp = 0.0, mTmp = 0.0, pTmp = 0.0, rAnchorTmp = 0.0;
                        std::unordered_set<uint32_t> probe2Recs;
                        evalCurrentSolution(rTmp, mTmp, pTmp, &rAnchorTmp, &probe2Recs);
                        const bool withinRaw = (rAtMStar <= 1e-12 || rTmp <= 2.05 * rAtMStar + 1e-5);
                        const bool withinMach = (mStar <= 1e-12 || mTmp <= 10.5 * mStar + 1e-5);
                        if (withinRaw && withinMach) {
                            rAtPStar = rTmp;
                            rAnchorAtPStar = rAnchorTmp;
                            const bool improvedPwr = (pTmp < pAtMStar * (1.0 - 1e-4));
                            const bool anchoredRef = (rAnchorAtMStar <= 1e-12 && rAnchorAtPStar > 1e-12);
                            pStar = pTmp;
                            if (improvedPwr || anchoredRef) {
                                calActiveRecs.insert(probe2Recs.begin(), probe2Recs.end());
                            }
                        }
                    }

                    if (guardRawRow != nullptr) {
                        guardRawRow->Clear();
                        guardRawRow->SetBounds(-kInf, kInf);
                    }
                    if (guardMachRow != nullptr) {
                        guardMachRow->Clear();
                        guardMachRow->SetBounds(-kInf, kInf);
                    }
                }

                const double rRef = (rAnchorAtMStar > 1e-12) ? rAnchorAtMStar : rAnchorAtPStar;

                balancedMachAlpha = 0.025;
                if (mStar > 1e-12 && rRef > 1e-12) {
                    balancedMachAlpha = std::clamp(0.025 * (rRef / mStar), 1e-12, 1e6);
                }
                balancedPStar = pStar;
                balancedPowerAlpha = 0.0;
                if (pStar > 1e-12) {
                    const double pwrAnchor = (rRef > 1e-12) ? rRef : (balancedMachAlpha * std::max(1.0, mStar));
                    balancedPowerAlpha = std::clamp(0.04 * (pwrAnchor / pStar), 1e-15, 1e6);
                }
                VLOG(1) << "ProductionGenerator: Stage 0b Balanced cal: mStar=" << mStar
                        << " rAtMStar=" << rAtMStar << " pAtMStar=" << pAtMStar
                        << " pStar=" << pStar << " rAtPStar=" << rAtPStar
                        << " machAlpha=" << balancedMachAlpha
                        << " pwrAlpha=" << balancedPowerAlpha;

                costPrimary = costRaw;
                // Cap extreme unused outlier machine/power terms (e.g. 1e18 EU research recipes or
                // tiny-rate candidates with huge Ruiz column scales in endgame cones) relative to
                // the feasible Balanced reference cost so Stage 1/2/3 and MILP budget rows stay
                // well-conditioned instead of dividing all active objective terms by 1e17 below
                // GLOP's dual tolerance.
                const double refBalObj = std::max(
                    1.0, rRef + balancedMachAlpha * mStar + balancedPowerAlpha * pStar);
                cachedRefBalObj = refBalObj;
                hasCachedBalancedCal = true;
                const double maxBalancedTerm = 1e6 * refBalObj;
                if (balancedMachAlpha > 0.0) {
                    for (size_t k = 0; k < numCands; ++k) {
                        if (costMach.x[k] > 0.0 && std::isfinite(costMach.x[k])) {
                            costPrimary.x[k] += std::min(costMach.x[k] * balancedMachAlpha, maxBalancedTerm);
                        }
                    }
                }
                if (balancedPowerAlpha > 0.0) {
                    for (size_t k = 0; k < numCands; ++k) {
                        if (costPower.x[k] > 0.0 && std::isfinite(costPower.x[k])) {
                            costPrimary.x[k] += std::min(costPower.x[k] * balancedPowerAlpha, maxBalancedTerm);
                        }
                    }
                }
                if (isStrictByproductStage1) {
                    costStage2 = costPrimary;
                    stage2Terms = bindLinearCost(costStage2, xVars, uVars, sVars);
                } else {
                    costStage1 = costPrimary;
                    stage1Terms = bindLinearCost(costStage1, xVars, uVars, sVars);
                }
            }
        }
    }

    // Solve Stage 1 (with bounded homogeneous co-product credits in Regime A before floor lock)
    stage1UsedRelaxedFeasTol = false;
    auto solveWithCoProductCredits = [&](const LinearCost& baseCost,
                                         const LpTerms& baseTerms,
                                         double& outObj,
                                         double* outMaxCoeff,
                                         bool* outRelaxed) -> MPSolver::ResultStatus {
        std::unique_ptr<MPSolver> homLp = createGlopSolver("ProductionGeneratorCoProdHom");
        coProductGamma.assign(numConeRes, 0.0);
        hasCoProductCredits = false;
        if (homLp != nullptr && !baseCost.empty()) {
            std::vector<MPVariable*> hx(numCands, nullptr);
            std::vector<MPVariable*> hu(numConeRes, nullptr);
            std::vector<MPVariable*> hs(numConeRes, nullptr);
            for (size_t k = 0; k < numCands; ++k) {
                const double ub = (strictPerpetualBanRecs.count(candidates[k].recipe_idx) > 0) ? 0.0 : kInf;
                hx[k] = homLp->MakeNumVar(0.0, ub, "hx_" + std::to_string(k));
            }
            for (size_t c = 0; c < numConeRes; ++c) {
                const uint32_t resIdx = coneResources[c];
                if (hasExternalVar[c]) {
                    const double ub =
                        (orphanGuardActive && c < orphanZeroLocked.size() && orphanZeroLocked[c])
                            ? 0.0
                            : kInf;
                    hu[c] = homLp->MakeNumVar(0.0, ub, "hu_" + std::to_string(c));
                }
                const bool forbidEx =
                    !isCoProductTargetRes[resIdx] && !isFixedTargetRes[resIdx] &&
                    isExcessForbiddenForRes(resIdx) && (demandByCone[c] <= 0.0);
                hs[c] = homLp->MakeNumVar(0.0, forbidEx ? 0.0 : kInf, "hs_" + std::to_string(c));
            }
            for (size_t c = 0; c < numConeRes; ++c) {
                MPConstraint* row = homLp->MakeRowConstraint(0.0, 0.0);
                if (hu[c] != nullptr) row->SetCoefficient(hu[c], 1.0);
                for (const auto& [k, coeff] : rowNetTerms[c]) {
                    row->SetCoefficient(hx[k], coeff);
                }
                row->SetCoefficient(hs[c], -1.0);
            }

            const LpTerms homBaseTerms = bindLinearCost(baseCost, hx, hu, hs);
            std::vector<double> gamma0(numConeRes, 0.0);
            bool anyGamma = false;
            for (size_t c = 0; c < numConeRes; ++c) {
                if (!isCoProductTargetRes[coneResources[c]]) continue;
                const double unitScaled = 1.0 / resScale[c];
                hs[c]->SetBounds(unitScaled, unitScaled);
                double vc = 0.0;
                const MPSolver::ResultStatus hSt = solveMinimizeStage(
                    *homLp, homBaseTerms, vc, nullptr, /*allowFeasTolRelaxOnInfeasible=*/false,
                    /*maxTotalMs=*/500);
                hs[c]->SetBounds(0.0, kInf);
                if (hSt == MPSolver::OPTIMAL && std::isfinite(vc) && vc > 1e-12) {
                    gamma0[c] = 0.75 * vc;
                    anyGamma = true;
                }
            }

            if (anyGamma) {
                // Joint-yield multi-co-product safety guard: guarantee cost(ray) >= (4/3)*sum gamma*s
                MPConstraint* jointRow = homLp->MakeRowConstraint(1.0, 1.0);
                for (size_t c = 0; c < numConeRes; ++c) {
                    if (gamma0[c] > 0.0) {
                        jointRow->SetCoefficient(hs[c], gamma0[c] * resScale[c]);
                    }
                }
                double rho = 0.0;
                const MPSolver::ResultStatus jSt = solveMinimizeStage(
                    *homLp, homBaseTerms, rho, nullptr, /*allowFeasTolRelaxOnInfeasible=*/false,
                    /*maxTotalMs=*/500);
                if (jSt == MPSolver::OPTIMAL && std::isfinite(rho) && rho > 1e-12) {
                    const double scaleFactor = (rho > 1.05) ? 1.0 : (0.75 * rho);
                    for (size_t c = 0; c < numConeRes; ++c) {
                        if (gamma0[c] > 0.0) {
                            coProductGamma[c] = gamma0[c] * scaleFactor;
                            hasCoProductCredits = true;
                        }
                    }
                }
            }
        }

        if (!hasCoProductCredits) {
            return solveMinimizeStage(
                *solver, baseTerms, outObj, outMaxCoeff,
                /*allowFeasTolRelaxOnInfeasible=*/false, /*maxTotalMs=*/0, /*forceFreshBasis=*/false,
                outRelaxed, &glopRetryHint);
        }
        LinearCost harvestCost = baseCost;
        for (size_t c = 0; c < numConeRes; ++c) {
            if (coProductGamma[c] > 0.0 && sVars[c] != nullptr) {
                harvestCost.s[c] -= coProductGamma[c] * resScale[c];
            }
        }
        const LpTerms harvestTerms = bindLinearCost(harvestCost, xVars, uVars, sVars);
        return solveMinimizeStage(
            *solver, harvestTerms, outObj, outMaxCoeff,
            /*allowFeasTolRelaxOnInfeasible=*/false, /*maxTotalMs=*/0, /*forceFreshBasis=*/false,
            outRelaxed, &glopRetryHint);
    };

    if (stage1Status != static_cast<int>(MPSolver::INFEASIBLE)) {
        const bool useRegimeACredits =
            (fixedTargetCount > 0 && coProductTargetCount > 0 &&
             !isStrictByproductStage1 && !coProductHarvestLocked);
        MPSolver::ResultStatus st1 = MPSolver::NOT_SOLVED;
        if (useRegimeACredits) {
            st1 = solveWithCoProductCredits(
                costStage1, stage1Terms, stage1Obj, &stage1MaxCoeff, &stage1UsedRelaxedFeasTol);
        } else {
            st1 = solveMinimizeStage(
                *solver, stage1Terms, stage1Obj, &stage1MaxCoeff,
                /*allowFeasTolRelaxOnInfeasible=*/false,
                /*maxTotalMs=*/0,
                /*forceFreshBasis=*/false,
                &stage1UsedRelaxedFeasTol,
                &glopRetryHint);
        }
        if (st1 == MPSolver::INFEASIBLE && lockFixedTargetExcessZero) {
            lockFixedTargetExcessZero = false;
            for (size_t c = 0; c < numConeRes; ++c) {
                if (isFixedTargetRes[coneResources[c]] && sVars[c] != nullptr) {
                    sVars[c]->SetUB(kInf);
                }
            }
            if (useRegimeACredits) {
                st1 = solveWithCoProductCredits(
                    costStage1, stage1Terms, stage1Obj, &stage1MaxCoeff, &stage1UsedRelaxedFeasTol);
            } else {
                st1 = solveMinimizeStage(
                    *solver, stage1Terms, stage1Obj, &stage1MaxCoeff,
                    /*allowFeasTolRelaxOnInfeasible=*/false,
                    /*maxTotalMs=*/0,
                    /*forceFreshBasis=*/false,
                    &stage1UsedRelaxedFeasTol,
                    &glopRetryHint);
            }
        }
        stage1Status = static_cast<int>(st1);
    }
}

void GenerateContext::eliminateStrictUngroundedCycles() {
    const bool runStrictChecks = (!req.auto_raw_inputs && !req.inputs.empty());
    const bool runFarkasChecks = runStrictChecks || (req.auto_raw_inputs && req.avoid_duplication_loops);
    if (!runFarkasChecks || stage1Status != static_cast<int>(MPSolver::OPTIMAL)) {
        return;
    }
    const double kInf = MPSolver::infinity();
    constexpr int kMaxUngroundedRounds = 16;
    bool recalibratedOnce = false;
    bool anyBannedThisCall = false;
    bool bannedCalRecipe = false;
    for (int round = 0; round < kMaxUngroundedRounds; ++round) {
        if (stage1Status != static_cast<int>(MPSolver::OPTIMAL)) break;
        auto& solver = lpModel->solver;
        auto& xVars = lpModel->xVars;
        auto& uVars = lpModel->uVars;
        auto& sVars = lpModel->sVars;
        auto& stage1Terms = lpModel->stage1Terms;
        const size_t curCandN = candidates.size();
        const size_t curConeN = coneResources.size();

        std::vector<size_t> activeKs;
        for (size_t k = 0; k < curCandN; ++k) {
            if (xVars[k] != nullptr && xVars[k]->solution_value() > kScaledZeroEps) {
                activeKs.push_back(k);
            }
        }
        if (activeKs.empty()) break;

        uint32_t banRecIdx = kInfDist;
        double bestRatio = -1.0;
        double bestFlow = -1.0;
        const char* detectKind = runStrictChecks ? "ungrounded" : "duplication-loop";

        auto computeBanStats = [&](size_t k, double& outRatio, double& outFlow) {
            const auto& cand = candidates[k];
            double inNorm = 0.0;
            double outNorm = 0.0;
            for (const auto& [resIdx, amt] : cand.in_amounts) {
                if (!index.isRateInvariant(resIdx)) inNorm += amt * resourceNormWeight(resIdx);
            }
            for (const auto& [resIdx, amt] : cand.out_amounts) {
                if (!index.isRateInvariant(resIdx)) outNorm += amt * resourceNormWeight(resIdx);
            }
            outRatio = outNorm / std::max(1e-12, inNorm);
            outFlow = xVars[k]->solution_value() * candScale[k] * outNorm;
        };
        auto considerBanCandidate = [&](size_t k) {
            double ratio = 0.0;
            double flow = 0.0;
            computeBanStats(k, ratio, flow);
            const uint32_t rIdx = candidates[k].recipe_idx;
            if (banRecIdx == kInfDist ||
                ratio > bestRatio + 1e-9 ||
                (std::abs(ratio - bestRatio) <= 1e-9 &&
                 (flow > bestFlow + 1e-9 ||
                  (std::abs(flow - bestFlow) <= 1e-9 && rIdx < banRecIdx)))) {
                banRecIdx = rIdx;
                bestRatio = ratio;
                bestFlow = flow;
            }
        };

        auto buildCandNetByRes = [&](size_t k,
                                     std::unordered_map<uint32_t, double>& outNet,
                                     bool& outHasNonEnergyIn,
                                     double& outNormSum) {
            outNet.clear();
            outHasNonEnergyIn = false;
            outNormSum = 0.0;
            const auto& cand = candidates[k];
            const bool dropOptionalMachineExtraIn =
                recipeHasAnyExtraIn(cand.recipe_idx) &&
                summarizeRecipeExtraInputs(*this, cand.recipe_idx, nullptr).in_count == 0;
            const auto& statIn = index.m_recipeStaticInputs[cand.recipe_idx];
            for (const auto& [resIdx, amt] : cand.out_amounts) {
                if (!index.isRateInvariant(resIdx) && amt > kZeroEps) {
                    outNet[resIdx] += amt;
                    outNormSum += amt * resourceNormWeight(resIdx);
                }
            }
            for (const auto& [resIdx, amt] : cand.in_amounts) {
                if (!index.isRateInvariant(resIdx) && amt > kZeroEps) {
                    // Skip machine-specific fuel extra_ports (e.g. fluid-steam on steam
                    // machines when an electric machine runs the same recipe without it)
                    // so fuel ports cannot mask a static perpetual-motion cycle.
                    if (dropOptionalMachineExtraIn &&
                        !std::binary_search(statIn.begin(), statIn.end(), resIdx)) {
                        continue;
                    }
                    outNet[resIdx] -= amt;
                    outHasNonEnergyIn = true;
                }
            }
        };

        auto peelCycleCore = [&](std::vector<size_t>& ks, bool peelUnproducedInputs) {
            if (ks.empty()) return;
            const size_t m = ks.size();
            std::vector<std::vector<uint32_t>> kIns(m);
            std::vector<std::vector<uint32_t>> kOuts(m);
            for (size_t i = 0; i < m; ++i) {
                const auto& cand = candidates[ks[i]];
                const bool dropOptionalMachineExtraIn =
                    recipeHasAnyExtraIn(cand.recipe_idx) &&
                    summarizeRecipeExtraInputs(*this, cand.recipe_idx, nullptr).in_count == 0;
                const auto& statIn = index.m_recipeStaticInputs[cand.recipe_idx];
                for (const auto& [resIdx, amt] : cand.in_amounts) {
                    if (index.isRateInvariant(resIdx) || amt <= kZeroEps) continue;
                    if (dropOptionalMachineExtraIn &&
                        !std::binary_search(statIn.begin(), statIn.end(), resIdx)) {
                        continue;
                    }
                    kIns[i].push_back(resIdx);
                }
                for (const auto& [resIdx, amt] : cand.out_amounts) {
                    if (index.isRateInvariant(resIdx) || amt <= kZeroEps) continue;
                    kOuts[i].push_back(resIdx);
                }
            }
            std::vector<uint8_t> alive(m, 1);
            bool changed = true;
            while (changed) {
                changed = false;
                std::unordered_map<uint32_t, int> prodCnt;
                std::unordered_map<uint32_t, int> consCnt;
                for (size_t i = 0; i < m; ++i) {
                    if (!alive[i]) continue;
                    for (uint32_t r : kOuts[i]) ++prodCnt[r];
                    for (uint32_t r : kIns[i]) ++consCnt[r];
                }
                for (size_t i = 0; i < m; ++i) {
                    if (!alive[i]) continue;
                    bool drop = false;
                    if (peelUnproducedInputs) {
                        for (uint32_t r : kIns[i]) {
                            if (prodCnt[r] == 0) {
                                drop = true;
                                break;
                            }
                        }
                    }
                    if (!drop) {
                        bool anyOutConsumed = false;
                        for (uint32_t r : kOuts[i]) {
                            if (consCnt[r] > 0) {
                                anyOutConsumed = true;
                                break;
                            }
                        }
                        if (!anyOutConsumed && !kIns[i].empty()) {
                            drop = true;
                        }
                    }
                    if (drop) {
                        alive[i] = 0;
                        changed = true;
                    }
                }
            }
            std::vector<size_t> kept;
            kept.reserve(m);
            for (size_t i = 0; i < m; ++i) {
                if (alive[i]) kept.push_back(ks[i]);
            }
            ks = std::move(kept);
        };

        // Finds an inclusion-minimal irreducible self-sustaining net-creating Farkas
        // certificate inside `poolKs`:
        //   Pass 1: MIN sum_i z_i  s.t.  B z >= 0,  sum_i (sum_r B_{r,i}) z_i == 1,  z_i >= 0
        //           (eliminates zero-net closed passive cycles immediately).
        //   Pass 2: Reweighted L1 when |S1| > 2 (shrinks support toward smallest creating cycle).
        //   Pass 3: Peel unconsumed converters (keep if still feasible).
        //   Pass 4: Exact inclusion-minimality drop-test on the tiny support ordered highest
        //           outNorm/inNorm first so volume-expanding passive converters (e.g.
        //           Water -> 160 Steam) are tested for exoneration before the true creator.
        auto findMinimalFarkasCore = [&](const std::vector<size_t>& poolKs,
                                         std::vector<size_t>& outCore) -> bool {
            outCore.clear();
            if (poolKs.empty()) return false;

            auto solveMinL1 = [&](const std::vector<size_t>& ks,
                                  const std::vector<double>* objWeights,
                                  std::vector<double>& outZ) -> bool {
                const size_t n = ks.size();
                outZ.assign(n, 0.0);
                if (n == 0) return false;
                std::unique_ptr<MPSolver> lp = createGlopSolver("MinimalFarkasCheck");
                if (lp == nullptr) return false;

                std::vector<MPVariable*> zVars(n, nullptr);
                std::map<uint32_t, std::vector<std::pair<size_t, double>>> resCols;
                MPConstraint* netRow = lp->MakeRowConstraint(1.0, 1.0);
                operations_research::MPObjective* obj = lp->MutableObjective();
                obj->SetMinimization();

                bool anyPosColNet = false;
                for (size_t i = 0; i < n; ++i) {
                    const size_t k = ks[i];
                    zVars[i] = lp->MakeNumVar(0.0, kInf, "z_" + std::to_string(i));
                    const double w = (objWeights && i < objWeights->size()) ? (*objWeights)[i] : 1.0;
                    obj->SetCoefficient(zVars[i], w);

                    std::unordered_map<uint32_t, double> netByRes;
                    bool hasNonEnergyIn = false;
                    double outNorm = 0.0;
                    buildCandNetByRes(k, netByRes, hasNonEnergyIn, outNorm);
                    const double colScale = (outNorm > 1e-30) ? (1.0 / outNorm) : 1.0;

                    double colNetSum = 0.0;
                    for (const auto& [resIdx, netAmt] : netByRes) {
                        if (std::abs(netAmt) <= kZeroEps) continue;
                        const double coeff = netAmt * resourceNormWeight(resIdx) * colScale;
                        resCols[resIdx].emplace_back(i, coeff);
                        colNetSum += coeff;
                    }
                    if (std::abs(colNetSum) > 1e-12) {
                        netRow->SetCoefficient(zVars[i], colNetSum);
                        if (colNetSum > 1e-12) anyPosColNet = true;
                    }
                }
                if (!anyPosColNet) return false;

                for (const auto& [resIdx, terms] : resCols) {
                    MPConstraint* rRow = lp->MakeRowConstraint(0.0, kInf);
                    for (const auto& [i, coeff] : terms) {
                        rRow->SetCoefficient(zVars[i], coeff);
                    }
                }

                if (lp->Solve() != MPSolver::OPTIMAL) {
                    return false;
                }
                bool anyPos = false;
                for (size_t i = 0; i < n; ++i) {
                    const double zv = zVars[i]->solution_value();
                    if (std::isfinite(zv) && zv > 1e-7) {
                        outZ[i] = zv;
                        anyPos = true;
                    }
                }
                return anyPos;
            };

            std::vector<double> z1;
            if (!solveMinL1(poolKs, nullptr, z1)) {
                return false;
            }
            std::vector<size_t> suppKs;
            for (size_t i = 0; i < poolKs.size(); ++i) {
                if (z1[i] > 1e-7) suppKs.push_back(poolKs[i]);
            }

            if (poolKs.size() > 2 && suppKs.size() > 2) {
                std::vector<double> rwWeights(poolKs.size(), 1.0);
                for (size_t i = 0; i < poolKs.size(); ++i) {
                    rwWeights[i] = 1.0 / (z1[i] + 1e-2);
                }
                std::vector<double> z2;
                if (solveMinL1(poolKs, &rwWeights, z2)) {
                    std::vector<size_t> supp2;
                    for (size_t i = 0; i < poolKs.size(); ++i) {
                        if (z2[i] > 1e-7) supp2.push_back(poolKs[i]);
                    }
                    if (!supp2.empty() && supp2.size() < suppKs.size()) {
                        suppKs = std::move(supp2);
                    }
                }
            }

            {
                std::vector<size_t> peeled = suppKs;
                peelCycleCore(peeled, /*peelUnproducedInputs=*/false);
                std::vector<double> zp;
                if (!peeled.empty() && peeled.size() < suppKs.size() &&
                    solveMinL1(peeled, nullptr, zp)) {
                    std::vector<size_t> narrowed;
                    for (size_t i = 0; i < peeled.size(); ++i) {
                        if (zp[i] > 1e-7) narrowed.push_back(peeled[i]);
                    }
                    if (!narrowed.empty()) {
                        suppKs = std::move(narrowed);
                    }
                }
            }

            const size_t nS = suppKs.size();
            if (nS > 1) {
                std::unique_ptr<MPSolver> miniLp = createGlopSolver("MinimalFarkasDrop");
                if (miniLp != nullptr) {
                    std::vector<MPVariable*> zVars(nS, nullptr);
                    std::map<uint32_t, std::vector<std::pair<size_t, double>>> resCols;
                    MPConstraint* netRow = miniLp->MakeRowConstraint(1.0, 1.0);
                    operations_research::MPObjective* obj = miniLp->MutableObjective();
                    obj->SetMinimization();
                    for (size_t i = 0; i < nS; ++i) {
                        const size_t k = suppKs[i];
                        zVars[i] = miniLp->MakeNumVar(0.0, kInf, "mz_" + std::to_string(i));
                        obj->SetCoefficient(zVars[i], 1.0);
                        std::unordered_map<uint32_t, double> netByRes;
                        bool hasNonEnergyIn = false;
                        double outNorm = 0.0;
                        buildCandNetByRes(k, netByRes, hasNonEnergyIn, outNorm);
                        const double colScale = (outNorm > 1e-30) ? (1.0 / outNorm) : 1.0;
                        double colNetSum = 0.0;
                        for (const auto& [resIdx, netAmt] : netByRes) {
                            if (std::abs(netAmt) <= kZeroEps) continue;
                            const double coeff = netAmt * resourceNormWeight(resIdx) * colScale;
                            resCols[resIdx].emplace_back(i, coeff);
                            colNetSum += coeff;
                        }
                        if (std::abs(colNetSum) > 1e-12) {
                            netRow->SetCoefficient(zVars[i], colNetSum);
                        }
                    }
                    for (const auto& [resIdx, terms] : resCols) {
                        MPConstraint* rRow = miniLp->MakeRowConstraint(0.0, kInf);
                        for (const auto& [i, coeff] : terms) {
                            rRow->SetCoefficient(zVars[i], coeff);
                        }
                    }
                    std::vector<size_t> order(nS);
                    for (size_t i = 0; i < nS; ++i) order[i] = i;
                    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
                        double ra = 0.0, fa = 0.0, rb = 0.0, fb = 0.0;
                        computeBanStats(suppKs[a], ra, fa);
                        computeBanStats(suppKs[b], rb, fb);
                        if (std::abs(ra - rb) > 1e-9) return ra > rb;
                        return candidates[suppKs[a]].recipe_idx < candidates[suppKs[b]].recipe_idx;
                    });
                    std::vector<uint8_t> kept(nS, 1);
                    size_t remaining = nS;
                    for (size_t idx : order) {
                        if (remaining <= 1) break;
                        zVars[idx]->SetUB(0.0);
                        if (miniLp->Solve() == MPSolver::OPTIMAL) {
                            kept[idx] = 0;
                            --remaining;
                        } else {
                            zVars[idx]->SetUB(kInf);
                        }
                    }
                    std::vector<size_t> irreducible;
                    irreducible.reserve(remaining);
                    for (size_t i = 0; i < nS; ++i) {
                        if (kept[i]) irreducible.push_back(suppKs[i]);
                    }
                    if (!irreducible.empty()) {
                        suppKs = std::move(irreducible);
                    }
                }
            }

            outCore = std::move(suppKs);
            return !outCore.empty();
        };

        std::vector<uint32_t> batchBanRecs;
        std::vector<size_t> ungroundedNodes;
        if (runStrictChecks) {
            std::vector<double> slotTotalSupply(curConeN, 0.0);
            for (size_t c = 0; c < curConeN; ++c) {
                if (uVars[c] != nullptr) {
                    slotTotalSupply[c] += std::max(0.0, uVars[c]->solution_value()) * resScale[c];
                }
            }
            for (size_t k : activeKs) {
                const double flow = xVars[k]->solution_value() * candScale[k];
                for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
                    if (amt <= kZeroEps) continue;
                    const int slot = resToConeSlot[resIdx];
                    if (slot >= 0) slotTotalSupply[static_cast<size_t>(slot)] += flow * amt;
                }
            }

            std::vector<uint8_t> resHasExtSupply(curConeN, 0);
            for (size_t c = 0; c < curConeN; ++c) {
                if (uVars[c] != nullptr) {
                    const double uRate = uVars[c]->solution_value() * resScale[c];
                    const double minGround = std::max(1e-9, 1e-6 * slotTotalSupply[c]);
                    if (uRate > minGround) {
                        resHasExtSupply[c] = 1;
                    }
                }
            }

            const size_t nAct = activeKs.size();
            std::vector<std::vector<size_t>> activeConsumersOfSlot(curConeN);
            std::vector<uint8_t> grounded(nAct, 0);
            std::queue<size_t> groundQ;

            for (size_t ai = 0; ai < nAct; ++ai) {
                const auto& cand = candidates[activeKs[ai]];
                bool hasNonEnergyIn = false;
                bool touchesExtIn = false;
                for (const auto& [resIdx, amt] : cand.in_amounts) {
                    if (amt <= kZeroEps || index.isRateInvariant(resIdx)) continue;
                    hasNonEnergyIn = true;
                    const int slot = resToConeSlot[resIdx];
                    if (slot >= 0) {
                        const size_t c = static_cast<size_t>(slot);
                        activeConsumersOfSlot[c].push_back(ai);
                        if (resHasExtSupply[c]) {
                            touchesExtIn = true;
                        }
                    }
                }
                if (!hasNonEnergyIn || touchesExtIn ||
                    (req.include_extractor_nodes && index.isStrictWorldExtractor(cand.recipe_idx))) {
                    grounded[ai] = 1;
                    groundQ.push(ai);
                }
            }

            std::vector<std::vector<size_t>> adj(nAct);
            for (size_t ai = 0; ai < nAct; ++ai) {
                const auto& cand = candidates[activeKs[ai]];
                for (const auto& [resIdx, amt] : cand.out_amounts) {
                    if (amt <= kZeroEps || index.isRateInvariant(resIdx)) continue;
                    const int slot = resToConeSlot[resIdx];
                    if (slot < 0) continue;
                    for (size_t bi : activeConsumersOfSlot[static_cast<size_t>(slot)]) {
                        if (bi != ai) adj[ai].push_back(bi);
                    }
                }
                std::sort(adj[ai].begin(), adj[ai].end());
                adj[ai].erase(std::unique(adj[ai].begin(), adj[ai].end()), adj[ai].end());
            }

            while (!groundQ.empty()) {
                const size_t u = groundQ.front();
                groundQ.pop();
                for (size_t v : adj[u]) {
                    if (!grounded[v]) {
                        grounded[v] = 1;
                        groundQ.push(v);
                    }
                }
            }

            for (size_t ai = 0; ai < nAct; ++ai) {
                if (!grounded[ai]) ungroundedNodes.push_back(ai);
            }

            if (!ungroundedNodes.empty()) {
                std::vector<int> disc(nAct, -1);
                std::vector<int> low(nAct, -1);
                std::vector<uint8_t> onStack(nAct, 0);
                std::vector<size_t> st;
                std::vector<int> sccId(nAct, -1);
                std::vector<std::vector<size_t>> sccs;
                int timer = 0;

                std::function<void(size_t)> tarjan = [&](size_t u) {
                    disc[u] = low[u] = timer++;
                    st.push_back(u);
                    onStack[u] = 1;
                    for (size_t v : adj[u]) {
                        if (grounded[v]) continue;
                        if (disc[v] < 0) {
                            tarjan(v);
                            low[u] = std::min(low[u], low[v]);
                        } else if (onStack[v]) {
                            low[u] = std::min(low[u], disc[v]);
                        }
                    }
                    if (low[u] == disc[u]) {
                        const int id = static_cast<int>(sccs.size());
                        std::vector<size_t> comp;
                        while (true) {
                            const size_t w = st.back();
                            st.pop_back();
                            onStack[w] = 0;
                            sccId[w] = id;
                            comp.push_back(w);
                            if (w == u) break;
                        }
                        sccs.push_back(std::move(comp));
                    }
                };
                for (size_t u : ungroundedNodes) {
                    if (disc[u] < 0) tarjan(u);
                }

                std::vector<uint8_t> sccHasIncoming(sccs.size(), 0);
                for (size_t u : ungroundedNodes) {
                    for (size_t v : adj[u]) {
                        if (!grounded[v] && sccId[u] != sccId[v]) {
                            sccHasIncoming[static_cast<size_t>(sccId[v])] = 1;
                        }
                    }
                }

                constexpr size_t kMaxBatchSccBans = 6;
                std::unordered_set<uint32_t> batchSeen;
                for (size_t si = 0; si < sccs.size(); ++si) {
                    if (sccHasIncoming[si]) continue;
                    std::vector<size_t> sccKs;
                    sccKs.reserve(sccs[si].size());
                    for (size_t ai : sccs[si]) sccKs.push_back(activeKs[ai]);

                    std::vector<size_t> blameKs = sccKs;
                    if (sccKs.size() > 2) {
                        std::vector<size_t> coreKs;
                        if (findMinimalFarkasCore(sccKs, coreKs)) {
                            blameKs = std::move(coreKs);
                        }
                    }

                    uint32_t sccBestRec = kInfDist;
                    double sccBestRatio = -1.0;
                    double sccBestFlow = -1.0;
                    for (size_t k : blameKs) {
                        considerBanCandidate(k);
                        double ratio = 0.0;
                        double flow = 0.0;
                        computeBanStats(k, ratio, flow);
                        const uint32_t rIdx = candidates[k].recipe_idx;
                        if (sccBestRec == kInfDist ||
                            ratio > sccBestRatio + 1e-9 ||
                            (std::abs(ratio - sccBestRatio) <= 1e-9 &&
                             (flow > sccBestFlow + 1e-9 ||
                              (std::abs(flow - sccBestFlow) <= 1e-9 && rIdx < sccBestRec)))) {
                            sccBestRec = rIdx;
                            sccBestRatio = ratio;
                            sccBestFlow = flow;
                        }
                    }
                    if (sccBestRec != kInfDist &&
                        strictPerpetualBanRecs.count(sccBestRec) == 0 &&
                        batchBanRecs.size() < kMaxBatchSccBans &&
                        batchSeen.insert(sccBestRec).second) {
                        batchBanRecs.push_back(sccBestRec);
                    }
                }
            }
        }

        if (ungroundedNodes.empty() && runFarkasChecks) {
            std::vector<size_t> nonExtKs;
            nonExtKs.reserve(activeKs.size());
            for (size_t k : activeKs) {
                const auto& cand = candidates[k];
                if (cand.is_extractor || index.isExtractorRecipe(cand.recipe_idx) ||
                    index.isStrictWorldExtractor(cand.recipe_idx)) {
                    continue;
                }
                std::unordered_map<uint32_t, double> netByRes;
                bool hasNonEnergyIn = false;
                double outNorm = 0.0;
                buildCandNetByRes(k, netByRes, hasNonEnergyIn, outNorm);
                if (!hasNonEnergyIn) {
                    continue;
                }
                nonExtKs.push_back(k);
            }

            peelCycleCore(nonExtKs, /*peelUnproducedInputs=*/true);

            std::vector<size_t> coreKs;
            if (!nonExtKs.empty() && findMinimalFarkasCore(nonExtKs, coreKs)) {
                detectKind = runStrictChecks ? "self-sustaining" : "duplication-loop";
                for (size_t k : coreKs) {
                    considerBanCandidate(k);
                }
            }
        }

        if (banRecIdx == kInfDist || strictPerpetualBanRecs.count(banRecIdx) > 0) {
            if (anyBannedThisCall && bannedCalRecipe && !recalibratedOnce &&
                req.objective == GeneratorObjectiveKind::Balanced) {
                recalibratedOnce = true;
                anyBannedThisCall = false;
                bannedCalRecipe = false;
                buildAndSolveStageD1();
                continue;
            }
            break;
        }

        auto makeActiveStage1Terms = [&]() -> LpTerms {
            if (!hasCoProductCredits) {
                return stage1Terms;
            }
            LinearCost harvestCost = costStage1;
            for (size_t c = 0; c < curConeN && c < coProductGamma.size(); ++c) {
                if (coProductGamma[c] > 0.0 && c < sVars.size() && sVars[c] != nullptr) {
                    harvestCost.s[c] -= coProductGamma[c] * resScale[c];
                }
            }
            return bindLinearCost(harvestCost, xVars, uVars, sVars);
        };
        const LpTerms activeTerms = makeActiveStage1Terms();

        auto banAndSolve = [&](const std::vector<uint32_t>& recsToBan,
                               std::vector<size_t>& outBannedCands) -> MPSolver::ResultStatus {
            outBannedCands.clear();
            for (uint32_t rIdx : recsToBan) {
                strictPerpetualBanRecs.insert(rIdx);
                for (size_t k = 0; k < curCandN; ++k) {
                    if (candidates[k].recipe_idx == rIdx && xVars[k] != nullptr && xVars[k]->ub() > 0.0) {
                        xVars[k]->SetUB(0.0);
                        outBannedCands.push_back(k);
                    }
                }
            }
            return solveMinimizeStage(
                *solver, activeTerms, stage1Obj, &stage1MaxCoeff,
                /*allowFeasTolRelaxOnInfeasible=*/false, /*maxTotalMs=*/0, /*forceFreshBasis=*/false,
                &stage1UsedRelaxedFeasTol, &glopRetryHint);
        };
        auto rollbackBan = [&](const std::vector<uint32_t>& recsToBan,
                               const std::vector<size_t>& bannedCands) {
            for (uint32_t rIdx : recsToBan) {
                strictPerpetualBanRecs.erase(rIdx);
            }
            for (size_t k : bannedCands) {
                xVars[k]->SetUB(kInf);
            }
        };

        MPSolver::ResultStatus st1 = static_cast<MPSolver::ResultStatus>(stage1Status);
        std::vector<uint32_t> activeBanList;
        std::vector<size_t> bannedCands;
        if (batchBanRecs.size() > 1) {
            VLOG(1) << "ProductionGenerator: " << (runStrictChecks ? "Strict-mode " : "Auto-Raw ")
                    << detectKind << " cycles detected (" << activeKs.size()
                    << " active nodes); batch-banning " << batchBanRecs.size()
                    << " disjoint source SCC recipes and re-solving.";
            activeBanList = batchBanRecs;
            st1 = banAndSolve(activeBanList, bannedCands);
            if (st1 != MPSolver::OPTIMAL) {
                rollbackBan(activeBanList, bannedCands);
                activeBanList.assign(1, banRecIdx);
                st1 = banAndSolve(activeBanList, bannedCands);
            }
        } else {
            VLOG(1) << "ProductionGenerator: " << (runStrictChecks ? "Strict-mode " : "Auto-Raw ")
                    << detectKind << " cycle detected (" << activeKs.size()
                    << " active nodes); banning recipe '"
                    << pkg->recipes[banRecIdx].id << "' (ratio=" << bestRatio << ") and re-solving.";
            activeBanList.assign(1, banRecIdx);
            st1 = banAndSolve(activeBanList, bannedCands);
        }
        if (st1 != MPSolver::OPTIMAL) {
            rollbackBan(activeBanList, bannedCands);
            st1 = solveMinimizeStage(
                *solver, activeTerms, stage1Obj, &stage1MaxCoeff,
                /*allowFeasTolRelaxOnInfeasible=*/false, /*maxTotalMs=*/0, /*forceFreshBasis=*/false,
                &stage1UsedRelaxedFeasTol, &glopRetryHint);
            stage1Status = static_cast<int>(st1);
            break;
        }
        stage1Status = static_cast<int>(st1);
        anyBannedThisCall = true;
        for (uint32_t rIdx : activeBanList) {
            if (calActiveRecs.count(rIdx) > 0) {
                bannedCalRecipe = true;
            }
        }
    }
    if (anyBannedThisCall && bannedCalRecipe && !recalibratedOnce &&
        req.objective == GeneratorObjectiveKind::Balanced) {
        buildAndSolveStageD1();
    }
}

StageFlow GenerateContext::runStageD1AndEnrichment() {
    if (widenTier == 0) {
        lockFixedTargetExcessZero = (hasCoProductTargets && fixedTargetCount > 0);
    }

    tLpStart = absl::Now();

    strictPerpetualBanRecs.clear();

    buildAndSolveStageD1();
    eliminateStrictUngroundedCycles();

    if (stage1Status == static_cast<int>(MPSolver::INFEASIBLE) && largeConeMode &&
        widenTier + 1 < maxWidenTiers && fwdUnreachedTargets == 0) {
        accumLpMs += absl::ToDoubleMilliseconds(absl::Now() - tLpStart);
        hasCachedBalancedCal = false;
        glopRetryHint = {};
        for (uint32_t blockedR : evalBlockedRecipesThisTier) {
            if (!excludedLargeConeRecipes[blockedR]) {
                excludedLargeConeRecipes[blockedR] = 1;
                ++totalBlockedEvalPruned;
            }
        }
        priorTierFailedInLp = true;
        return StageFlow::RetryNextWidenTier;
    }

    // Post-LP Active-Byproduct Multi-Hop Recycling Enrichment (1-2 rounds, up to 4 hops):
    // Inspect the actual unconsumed excess byproducts (s_c > 0) and active demanded resources
    // (targets, active external inputs u_c > 0, and inputs of active recipes x_k > 0) from
    // Stage 1, and run a surgical multi-hop forward search to discover recycling loops that
    // Pass 3b could not reach (e.g. 2-4 hop loops on 200k-recipe packs like GTNH Platline).
    if (stage1Status == static_cast<int>(MPSolver::OPTIMAL)) {
        std::vector<uint32_t> tmpOuts;
        auto evalCurrentBypObj = [&]() -> double {
            const size_t cn = coneResources.size();
            const size_t kn = candidates.size();
            std::vector<double> xs(kn, 0.0), us(cn, 0.0), ss(cn, 0.0);
            for (size_t k = 0; k < kn; ++k) {
                if (lpModel->xVars[k] != nullptr && std::isfinite(lpModel->xVars[k]->solution_value()) &&
                    lpModel->xVars[k]->solution_value() > kScaledZeroEps) {
                    xs[k] = lpModel->xVars[k]->solution_value();
                }
            }
            for (size_t c = 0; c < cn; ++c) {
                if (lpModel->uVars[c] != nullptr && std::isfinite(lpModel->uVars[c]->solution_value()) &&
                    lpModel->uVars[c]->solution_value() > kScaledZeroEps) {
                    us[c] = lpModel->uVars[c]->solution_value();
                }
                if (lpModel->sVars[c] != nullptr && std::isfinite(lpModel->sVars[c]->solution_value()) &&
                    lpModel->sVars[c]->solution_value() > kScaledZeroEps) {
                    ss[c] = lpModel->sVars[c]->solution_value();
                }
            }
            return costByp.evaluate(xs, us, ss);
        };
        const double preEnrichStage1Obj = stage1Obj;
        double prevEnrichStage1Obj = stage1Obj;
        double prevEnrichBypObj = evalCurrentBypObj();
        size_t totalEnrichAdded = 0;
        for (size_t enrichRound = 0;
             enrichRound < kMaxEnrichmentRounds && totalEnrichAdded < kMaxEnrichmentRecipes;
             ++enrichRound) {
            if (isCancelled(cancelFlag)) {
                result.status = GeneratorStatus::Cancelled;
                finalizeTiming();
                return StageFlow::ReturnEarly;
            }
            const size_t curConeN = coneResources.size();
            const size_t curCandN = candidates.size();
            const size_t remEnrichBudget = kMaxEnrichmentRecipes - totalEnrichAdded;

            std::vector<std::pair<double, uint32_t>> activeExcessScored;
            std::vector<uint8_t> activeDemandRes(numRes, 0);
            std::vector<uint8_t> seenCoProd(numRes, 0);
            std::vector<uint32_t> activeCoProdRes;
            for (const auto& t : targets) {
                activeDemandRes[t.res_idx] = 1;
            }
            double maxNormExcess = 0.0;
            for (size_t c = 0; c < curConeN; ++c) {
                const uint32_t resIdx = coneResources[c];
                if (lpModel->uVars[c] != nullptr && lpModel->uVars[c]->solution_value() > kScaledZeroEps) {
                    activeDemandRes[resIdx] = 1;
                }
                if (demandByCone[c] <= 0.0 &&
                    !isCoProductTargetRes[resIdx] &&
                    lpModel->sVars[c] != nullptr && lpModel->sVars[c]->solution_value() > kScaledZeroEps &&
                    !index.isRateInvariant(resIdx)) {
                    const double normEx = lpModel->sVars[c]->solution_value() * resourceNormWeight(resIdx);
                    maxNormExcess = std::max(maxNormExcess, normEx);
                    activeExcessScored.emplace_back(normEx, resIdx);
                }
            }
            for (size_t k = 0; k < curCandN; ++k) {
                if (lpModel->xVars[k] != nullptr && lpModel->xVars[k]->solution_value() > kScaledZeroEps) {
                    for (const auto& [inRes, amt] : candidates[k].in_amounts) {
                        if (amt > kZeroEps) {
                            activeDemandRes[inRes] = 1;
                        }
                    }
                    // Also track active non-target co-products of active multi-output recipes
                    // even when s_c == 0 (e.g. an expensive detour loop is currently absorbing it).
                    if (!candidates[k].is_disposal && candidates[k].out_amounts.size() > 1) {
                        for (const auto& [outRes, amt] : candidates[k].out_amounts) {
                            if (amt <= kZeroEps || index.isRateInvariant(outRes) || seenCoProd[outRes]) continue;
                            const size_t c = static_cast<size_t>(resToConeSlot[outRes]);
                            if (demandByCone[c] > 0.0 || isCoProductTargetRes[outRes]) continue;
                            if (lpModel->sVars[c] != nullptr && lpModel->sVars[c]->solution_value() > kScaledZeroEps) continue;
                            if (index.m_consumersOf[outRes].size() > 256) continue;
                            seenCoProd[outRes] = 1;
                            activeCoProdRes.push_back(outRes);
                        }
                    }
                }
            }
            if (activeExcessScored.empty() && activeCoProdRes.empty()) break;

            // Prioritize substantial excess byproducts (largest normalized flow first) and skip
            // trace numerical dust (< 0.1% of the largest excess) so the enrichment budget targets
            // genuine recovery loops like Platline Salt rather than trace hydrocarbon noise.
            std::sort(activeExcessScored.begin(), activeExcessScored.end(),
                      [](const auto& a, const auto& b) {
                          if (std::abs(a.first - b.first) > 1e-12) return a.first > b.first;
                          return a.second < b.second;
                      });
            std::vector<uint32_t> activeExcessRes;
            activeExcessRes.reserve(activeExcessScored.size());
            const double minNormExcess = maxNormExcess * 1e-3;
            for (const auto& [normEx, resIdx] : activeExcessScored) {
                if (normEx >= minNormExcess) {
                    activeExcessRes.push_back(resIdx);
                }
            }
            if (activeExcessRes.empty() && activeCoProdRes.empty()) break;

            const absl::Time tEnrichPruneStart = absl::Now();
            std::vector<int8_t> reachedHop(numRes, -1);
            std::vector<uint32_t> rootSourceRes(numRes, kInfDist);
            // resIdx -> up to 2 shortest-hop parent edges (recipeIdx, prevRes)
            std::unordered_map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>> parentEdges;
            std::unordered_map<uint32_t, size_t> chainsFoundPerRoot;

            std::vector<uint32_t> frontier;
            frontier.reserve(activeExcessRes.size());
            for (uint32_t exRes : activeExcessRes) {
                if (reachedHop[exRes] < 0) {
                    reachedHop[exRes] = 0;
                    rootSourceRes[exRes] = exRes;
                    frontier.push_back(exRes);
                }
            }

            auto enrichAvailPred = [&](uint32_t ri) -> bool {
                return reachedHop[ri] >= 0 || producible[ri] != 0 ||
                       (hasExternalSupply(ri) && !isOrphanNonExtractableRaw(ri));
            };

            auto enrichSideInputsOk = [&](uint32_t rIdx, uint32_t curRes) -> bool {
                for (uint32_t inRes : index.m_recipeMandatoryInputs[rIdx]) {
                    if (inRes == curRes) continue;
                    if (!enrichAvailPred(inRes)) return false;
                }
                for (const auto& grp : index.m_recipeParamInputGroups[rIdx]) {
                    if (grp.allow_none) continue;
                    bool anyOk = false;
                    for (uint32_t cr : grp.candidate_res_indices) {
                        if (cr == curRes || enrichAvailPred(cr)) {
                            anyOk = true;
                            break;
                        }
                    }
                    if (!anyOk) return false;
                }
                if (allMachinesBlockedByExtraInputsPred(rIdx, enrichAvailPred, nullptr, /*ignoreRateInvariant=*/true)) {
                    return false;
                }
                return true;
            };

            std::vector<uint32_t> newRecycleRecipes;
            std::vector<uint8_t> queuedNewRec(numRec, 0);
            auto addEnrichRecipe = [&](uint32_t rIdx) {
                if (aliveRec[rIdx] || queuedNewRec[rIdx]) return;
                if (newRecycleRecipes.size() >= remEnrichBudget) return;
                queuedNewRec[rIdx] = 1;
                newRecycleRecipes.push_back(rIdx);
            };

            std::function<void(uint32_t, int)> backtrackParents = [&](uint32_t resIdx, int depthLeft) {
                if (depthLeft <= 0 || reachedHop[resIdx] <= 0) return;
                auto pit = parentEdges.find(resIdx);
                if (pit == parentEdges.end()) return;
                for (const auto& [pRec, prevR] : pit->second) {
                    addEnrichRecipe(pRec);
                    backtrackParents(prevR, depthLeft - 1);
                }
            };

            for (int hop = 0; hop < static_cast<int>(kMaxActiveRecycleHops); ++hop) {
                if (frontier.empty() || newRecycleRecipes.size() >= remEnrichBudget) break;
                std::vector<uint32_t> nextFrontier;
                constexpr size_t kMaxFrontierPerHop = 512;

                for (uint32_t curRes : frontier) {
                    if (newRecycleRecipes.size() >= remEnrichBudget) break;
                    const size_t maxCons = (hop == 0) ? 256u : 128u;
                    if (index.m_consumersOf[curRes].size() > maxCons) continue;
                    const uint32_t rootR = rootSourceRes[curRes];

                    for (uint32_t rIdx : index.m_consumersOf[curRes]) {
                        if (newRecycleRecipes.size() >= remEnrichBudget) break;
                        if (aliveRec[rIdx] || index.m_isExtractorRecipe[rIdx] || index.m_isDisposalRecipe[rIdx] ||
                            isBlockedStrictWorldExtractor(rIdx)) {
                            continue;
                        }
                        if (!isRecipeAllowed(rIdx)) continue;
                        if (!enrichSideInputsOk(rIdx, curRes)) continue;

                        recipeOutputsForCone(rIdx, tmpOuts);
                        bool hitsDemand = false;
                        for (uint32_t outRes : tmpOuts) {
                            if (outRes == curRes) continue;
                            if (activeDemandRes[outRes]) {
                                hitsDemand = true;
                                break;
                            }
                        }

                        if (hitsDemand) {
                            if (chainsFoundPerRoot[rootR] < kMaxEnrichmentChainsPerRes) {
                                ++chainsFoundPerRoot[rootR];
                                addEnrichRecipe(rIdx);
                                backtrackParents(curRes, hop);
                            }
                            continue;
                        }

                        if (hop + 1 < static_cast<int>(kMaxActiveRecycleHops)) {
                            for (uint32_t outRes : tmpOuts) {
                                if (outRes == curRes || index.isRateInvariant(outRes)) continue;
                                if (reachedHop[outRes] >= 0 && reachedHop[outRes] < hop + 1) continue;
                                if (reachedHop[outRes] < 0) {
                                    if (nextFrontier.size() >= kMaxFrontierPerHop) continue;
                                    reachedHop[outRes] = static_cast<int8_t>(hop + 1);
                                    rootSourceRes[outRes] = rootR;
                                    nextFrontier.push_back(outRes);
                                }
                                auto& pList = parentEdges[outRes];
                                if (pList.size() < 2) {
                                    bool dup = false;
                                    for (const auto& [pr, _] : pList) {
                                        if (pr == rIdx) {
                                            dup = true;
                                            break;
                                        }
                                    }
                                    if (!dup) {
                                        pList.emplace_back(rIdx, curRes);
                                    }
                                }
                            }
                        }
                    }
                }
                frontier = std::move(nextFrontier);
            }

            // Surgical 1-hop direct feedback enrichment for active zero-excess co-products:
            // catches simple adapters/uncanning recipes (static_input_count <= 2) omitted by
            // Pass 3b when an expensive cycle was absorbing 100% of the co-product (s_c == 0).
            if (!activeCoProdRes.empty() && newRecycleRecipes.size() < remEnrichBudget) {
                std::sort(activeCoProdRes.begin(), activeCoProdRes.end(), [&](uint32_t a, uint32_t b) {
                    const size_t ca = index.m_consumersOf[a].size();
                    const size_t cb = index.m_consumersOf[b].size();
                    if (ca != cb) return ca < cb;
                    return a < b;
                });
                constexpr size_t kMaxCoProdEnrichPerRound = 16;
                size_t coProdAdded = 0;
                std::vector<uint32_t> simpleCands;
                for (uint32_t coRes : activeCoProdRes) {
                    if (coProdAdded >= kMaxCoProdEnrichPerRound || newRecycleRecipes.size() >= remEnrichBudget) {
                        break;
                    }
                    simpleCands.clear();
                    for (uint32_t rIdx : index.m_consumersOf[coRes]) {
                        if (aliveRec[rIdx] || queuedNewRec[rIdx] ||
                            index.m_isExtractorRecipe[rIdx] || index.m_isDisposalRecipe[rIdx] ||
                            isBlockedStrictWorldExtractor(rIdx)) {
                            continue;
                        }
                        if (index.m_recipeStaticInputs[rIdx].size() > 2) continue;
                        if (!isRecipeAllowed(rIdx)) continue;
                        if (!enrichSideInputsOk(rIdx, coRes)) continue;
                        recipeOutputsForCone(rIdx, tmpOuts);
                        bool hitsDemand = false;
                        for (uint32_t outRes : tmpOuts) {
                            if (outRes != coRes && activeDemandRes[outRes]) {
                                hitsDemand = true;
                                break;
                            }
                        }
                        if (hitsDemand) {
                            simpleCands.push_back(rIdx);
                        }
                    }
                    std::sort(simpleCands.begin(), simpleCands.end(), [&](uint32_t a, uint32_t b) {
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
                    });
                    for (size_t i = 0; i < simpleCands.size() && i < 2; ++i) {
                        if (coProdAdded >= kMaxCoProdEnrichPerRound || newRecycleRecipes.size() >= remEnrichBudget) {
                            break;
                        }
                        const size_t beforeSz = newRecycleRecipes.size();
                        addEnrichRecipe(simpleCands[i]);
                        if (newRecycleRecipes.size() > beforeSz) {
                            ++coProdAdded;
                        }
                    }
                }
            }

            if (newRecycleRecipes.empty()) {
                break;
            }

            // Commit newly discovered recycling recipes into the cone and attach any required extractors
            for (uint32_t rIdx : newRecycleRecipes) {
                aliveRec[rIdx] = 1;
                finalConeRecipes.push_back(rIdx);
                for (uint32_t inRes : index.m_recipeStaticInputs[rIdx]) {
                    inConeRes[inRes] = 1;
                }
                recipeOutputsForCone(rIdx, tmpOuts);
                for (uint32_t outRes : tmpOuts) {
                    inConeRes[outRes] = 1;
                    producible[outRes] = 1;
                }
            }
            if (req.include_extractor_nodes) {
                const size_t baseNewCount = newRecycleRecipes.size();
                for (size_t ni = 0; ni < baseNewCount; ++ni) {
                    const uint32_t rIdx = newRecycleRecipes[ni];
                    for (uint32_t inRes : index.m_recipeStaticInputs[rIdx]) {
                        if (!index.isNaturalRaw(inRes)) continue;
                        for (uint32_t extIdx : index.m_extractorsOf[inRes]) {
                            if (aliveRec[extIdx] || !isExtractorAllowedFor(extIdx, inRes)) continue;
                            aliveRec[extIdx] = 1;
                            finalConeRecipes.push_back(extIdx);
                            newRecycleRecipes.push_back(extIdx);
                            producible[inRes] = 1;
                        }
                    }
                }
            }
            const double enrichPruneMs = absl::ToDoubleMilliseconds(absl::Now() - tEnrichPruneStart);
            accumPruneMs += enrichPruneMs;
            accumLpMs -= enrichPruneMs;
            result.stats.prune_time_ms = accumPruneMs;
            totalEnrichAdded += newRecycleRecipes.size();

            // Evaluate only the newly discovered recycling recipes and re-solve Stage D LP
            const size_t prevCandCount = candidates.size();
            const absl::Time tEnrichEvalStart = absl::Now();
            evaluateRecipesBatch(newRecycleRecipes);
            const double enrichEvalMs = absl::ToDoubleMilliseconds(absl::Now() - tEnrichEvalStart);
            accumEvalMs += enrichEvalMs;
            accumLpMs -= enrichEvalMs;
            result.stats.eval_time_ms = accumEvalMs;
            result.stats.final_cone_recipes = finalConeRecipes.size();
            result.stats.evaluated_candidates = candidates.size();

            if (candidates.size() == prevCandCount) {
                break;
            }

            buildAndSolveStageD1(/*reuseBalancedCal=*/true);
            eliminateStrictUngroundedCycles();
            if (stage1Status != static_cast<int>(MPSolver::OPTIMAL)) {
                // Defensive rollback if numerical conditioning regressed
                candidates.resize(prevCandCount);
                result.stats.evaluated_candidates = candidates.size();
                buildAndSolveStageD1(/*reuseBalancedCal=*/true);
                eliminateStrictUngroundedCycles();
                break;
            }
            const double curStage1Obj = stage1Obj;
            const double curBypObj = evalCurrentBypObj();
            const bool improvedPrimary =
                curStage1Obj < prevEnrichStage1Obj * (1.0 - 1e-6) - 1e-9;
            const bool improvedByp =
                curBypObj < prevEnrichBypObj * (1.0 - 1e-6) - 1e-9;
            prevEnrichStage1Obj = curStage1Obj;
            prevEnrichBypObj = curBypObj;
            if (!improvedPrimary && !improvedByp) {
                break;
            }
        }
        if (totalEnrichAdded > 0 &&
            req.objective == GeneratorObjectiveKind::Balanced &&
            stage1Obj < 0.90 * preEnrichStage1Obj) {
            buildAndSolveStageD1(/*reuseBalancedCal=*/false);
            eliminateStrictUngroundedCycles();
        }
        result.stats.recycling_enrichment_recipes = totalEnrichAdded;
        if (result.cone_trace.has_value()) {
            result.cone_trace->recycling_enrichment_recipes = totalEnrichAdded;
        }
    }

    if (autoOnlyFailedUnbounded) {
        result.status = GeneratorStatus::InvalidRequest;
        result.error_message =
            "Auto (co-product) targets are unbounded by the specified input caps; "
            "add a Fixed target or cap the upstream input.";
        result.stats.lp_time_ms = std::max(0.0, accumLpMs + absl::ToDoubleMilliseconds(absl::Now() - tLpStart));
        finalizeTiming();
        return StageFlow::ReturnEarly;
    }

    // Regime A Harvest Floor Lock: after Stage 1 + strict ungrounded cycle bans + enrichment
    // converge using bounded negative co-product export credits, lock a 99.99% floor on every
    // harvested co-product and re-solve Stage 1 ONCE on the purely non-negative costStage1 so
    // Stage 2, Stage 3, MILP, Polish, and Rebal stay 100% non-negative and well-conditioned.
    if (hasCoProductTargets && fixedTargetCount > 0 && !isStrictByproductStage1 &&
        stage1Status == static_cast<int>(MPSolver::OPTIMAL) && !coProductHarvestLocked) {
        const size_t numConeRes = coneResources.size();
        const size_t numCands = candidates.size();
        std::vector<double> preX(numCands, 0.0), preU(numConeRes, 0.0), preS(numConeRes, 0.0);
        for (size_t k = 0; k < numCands; ++k) {
            if (lpModel->xVars[k] != nullptr) {
                const double xv = lpModel->xVars[k]->solution_value();
                if (std::isfinite(xv) && xv > 0.0) preX[k] = xv;
            }
        }
        for (size_t c = 0; c < numConeRes; ++c) {
            if (lpModel->uVars[c] != nullptr) {
                const double uv = lpModel->uVars[c]->solution_value();
                if (std::isfinite(uv) && uv > 0.0) preU[c] = uv;
            }
            if (lpModel->sVars[c] != nullptr) {
                const double sv = lpModel->sVars[c]->solution_value();
                if (std::isfinite(sv) && sv > 0.0) preS[c] = sv;
            }
        }
        preLockStage1Primary = relaxedPrimaryCost().evaluate(preX, preU, preS);
        coProductFloorScaled.assign(numConeRes, 0.0);
        for (size_t c = 0; c < numConeRes; ++c) {
            if (!isCoProductTargetRes[coneResources[c]] || lpModel->sVars[c] == nullptr) continue;
            const double sv = preS[c];
            if (std::isfinite(sv) && sv > kScaledZeroEps) {
                coProductFloorScaled[c] = sv * (1.0 - 1e-6);
                lpModel->sVars[c]->SetLB(sv * (1.0 - 1e-9));
            }
        }
        coProductHarvestLocked = true;
        stage1Status = static_cast<int>(solveMinimizeStage(
            *lpModel->solver, lpModel->stage1Terms, stage1Obj, &stage1MaxCoeff,
            /*allowFeasTolRelaxOnInfeasible=*/false,
            /*maxTotalMs=*/0,
            /*forceFreshBasis=*/false,
            &stage1UsedRelaxedFeasTol,
            &glopRetryHint));
    }

    return StageFlow::Proceed;
}

bool GenerateContext::runStageD23AndInfeasibility() {
    const double kInf = MPSolver::infinity();
    const size_t numConeRes = coneResources.size();
    const size_t numCands = candidates.size();
    const MPSolver::ResultStatus st1 = static_cast<MPSolver::ResultStatus>(stage1Status);

    if (st1 == MPSolver::INFEASIBLE) {
        // --------------------------------------------------------------------
        // Tier 2 & Tier 3 Infeasibility Diagnostics (§2.4)
        // --------------------------------------------------------------------
        result.status = GeneratorStatus::Infeasible;
        result.infeasibility.tier = 2;

        // Probe A: Max-Achievement Water-Filling LP (maximize S in [0, 1])
        if (!isCancelled(cancelFlag)) {
            auto probeA = createGlopSolver("GenProbeA");
            std::vector<MPVariable*> ax(numCands, nullptr);
            for (size_t k = 0; k < numCands; ++k) {
                ax[k] = probeA->MakeNumVar(0.0, kInf, "x_" + std::to_string(k));
            }
            std::vector<MPVariable*> au(numConeRes, nullptr);
            std::vector<MPVariable*> as(numConeRes, nullptr);
            for (size_t c = 0; c < numConeRes; ++c) {
                const uint32_t resIdx = coneResources[c];
                if (hasExternalVar[c]) {
                    const double ub = inputUnlimited[resIdx] ? kInf : (inputCap[resIdx] / resScale[c]);
                    au[c] = probeA->MakeNumVar(0.0, ub, "u_" + std::to_string(c));
                }
                const auto [asLb, asUb] = sBoundsForSlot(c, /*enforceCoProdFloor=*/false);
                as[c] = probeA->MakeNumVar(asLb, asUb, "s_" + std::to_string(c));
            }
            MPVariable* varS = probeA->MakeNumVar(0.0, 1.0, "S");

            for (size_t c = 0; c < numConeRes; ++c) {
                MPConstraint* row = probeA->MakeRowConstraint(0.0, 0.0);
                if (au[c] != nullptr) row->SetCoefficient(au[c], 1.0);
                for (const auto& [k, coeff] : rowNetTerms[c]) {
                    row->SetCoefficient(ax[k], coeff);
                }
                row->SetCoefficient(as[c], -1.0);
                if (demandByCone[c] > 0.0) {
                    row->SetCoefficient(varS, -(demandByCone[c] / resScale[c]));
                }
            }

            std::vector<std::pair<size_t, MPConstraint*>> extCapRows;
            for (size_t c = 0; c < numConeRes; ++c) {
                if (extractorsByCone[c].empty()) continue;
                const uint32_t resIdx = coneResources[c];
                if (inputUnlimited[resIdx]) continue;
                double maxCoeff = 1.0;
                for (size_t k : extractorsByCone[c]) {
                    auto it = candidates[k].out_amounts.find(resIdx);
                    if (it != candidates[k].out_amounts.end()) {
                        maxCoeff = std::max(maxCoeff, (it->second * candScale[k]) / resScale[c]);
                    }
                }
                const double invScale = 1.0 / maxCoeff;
                MPConstraint* capRow = probeA->MakeRowConstraint(-kInf, (inputCap[resIdx] / resScale[c]) * invScale);
                if (au[c] != nullptr) capRow->SetCoefficient(au[c], invScale);
                for (size_t k : extractorsByCone[c]) {
                    auto it = candidates[k].out_amounts.find(resIdx);
                    if (it != candidates[k].out_amounts.end() && it->second > kZeroEps) {
                        capRow->SetCoefficient(ax[k], ((it->second * candScale[k]) / resScale[c]) * invScale);
                    }
                }
                extCapRows.emplace_back(c, capRow);
            }

            auto* objA = probeA->MutableObjective();
            objA->SetCoefficient(varS, 1.0);
            objA->SetOptimizationDirection(true);

            if (solveGlopWithRetry(*probeA) == MPSolver::OPTIMAL) {
                const double sStar = std::clamp(varS->solution_value(), 0.0, 1.0);
                result.infeasibility.max_achievable_saturation = sStar;

                if (sStar > 1e-6 && sStar < 1.0 - 1e-6) {
                    std::vector<std::string> bottlenecks;
                    for (size_t c = 0; c < numConeRes; ++c) {
                        const uint32_t resIdx = coneResources[c];
                        if (au[c] != nullptr && !inputUnlimited[resIdx] &&
                            au[c]->basis_status() == MPSolver::AT_UPPER_BOUND &&
                            au[c]->reduced_cost() > 1e-7) {
                            bottlenecks.push_back(resourceDisplayName(*pkg, pkg->resources[resIdx].id));
                        }
                    }
                    for (const auto& [c, capRow] : extCapRows) {
                        if (capRow->dual_value() > 1e-7) {
                            bottlenecks.push_back(resourceDisplayName(*pkg, pkg->resources[coneResources[c]].id));
                        }
                    }
                    std::sort(bottlenecks.begin(), bottlenecks.end());
                    bottlenecks.erase(std::unique(bottlenecks.begin(), bottlenecks.end()), bottlenecks.end());

                    const std::string pctStr = numfmt::formatNumber(sStar * 100.0, numfmt::DisplayPrecision::Fixed1);
                    GeneratorDiagnostic diag;
                    diag.summary = "Maximum achievable with current limits: " + pctStr + "%";
                    if (!bottlenecks.empty()) {
                        diag.summary += ", limited by ";
                        for (size_t i = 0; i < bottlenecks.size(); ++i) {
                            if (i > 0) diag.summary += ", ";
                            diag.summary += bottlenecks[i];
                        }
                    }
                    diag.summary += ".";

                    std::ostringstream detailOss;
                    for (size_t i = 0; i < targets.size(); ++i) {
                        if (i > 0) detailOss << "; ";
                        detailOss << resourceDisplayName(*pkg, targets[i].res_id) << ": "
                                  << formatResourceRate(*pkg, targets[i].res_id, targets[i].rate_per_s * sStar,
                                                        displayUnit, req.display_precision)
                                  << " of "
                                  << formatResourceRate(*pkg, targets[i].res_id, targets[i].rate_per_s,
                                                        displayUnit, req.display_precision);
                    }
                    diag.detail = detailOss.str();
                    diag.fixes.push_back(GeneratorFixAction{
                        GeneratorFixKind::ScaleTargetsToMax,
                        {},
                        "Generate Max Achievable (" + pctStr + "%)",
                        sStar
                    });
                    result.infeasibility.diagnostics.push_back(std::move(diag));
                }
            }
        }

        // Probe B: Minimum Input / Byproduct Deficit Elastic LP
        bool probeBSolved = false;
        if (!isCancelled(cancelFlag)) {
            auto probeB = createGlopSolver("GenProbeB");
            std::vector<MPVariable*> bx(numCands, nullptr);
            for (size_t k = 0; k < numCands; ++k) {
                bx[k] = probeB->MakeNumVar(0.0, kInf, "x_" + std::to_string(k));
            }
            std::vector<MPVariable*> bu(numConeRes, nullptr);
            std::vector<MPVariable*> bs(numConeRes, nullptr);
            std::vector<MPVariable*> bDeltaIn(numConeRes, nullptr);
            std::vector<MPVariable*> bDeltaByp(numConeRes, nullptr);

            for (size_t c = 0; c < numConeRes; ++c) {
                const uint32_t resIdx = coneResources[c];
                if (hasExternalVar[c]) {
                    const double ub = inputUnlimited[resIdx] ? kInf : (inputCap[resIdx] / resScale[c]);
                    bu[c] = probeB->MakeNumVar(0.0, ub, "u_" + std::to_string(c));
                }
                // Elastic input slack on capped, disabled, or strict-excluded raw resources
                const bool isCapped = availInput[resIdx] && !inputUnlimited[resIdx];
                const bool isDisabledOrStrictRaw =
                    disabledInput[resIdx] || (!req.auto_raw_inputs && index.isNaturalRaw(resIdx) && !availInput[resIdx]);
                if (isCapped || isDisabledOrStrictRaw) {
                    bDeltaIn[c] = probeB->MakeNumVar(0.0, kInf, "din_" + std::to_string(c));
                }

                const auto [bsLb, bsUb] = sBoundsForSlot(c, /*enforceCoProdFloor=*/false);
                if (bsUb <= 0.0) {
                    bDeltaByp[c] = probeB->MakeNumVar(0.0, kInf, "dbyp_" + std::to_string(c));
                    bs[c] = bDeltaByp[c];
                } else {
                    bs[c] = probeB->MakeNumVar(bsLb, bsUb, "s_" + std::to_string(c));
                }
            }

            for (size_t c = 0; c < numConeRes; ++c) {
                const double rhs = demandByCone[c] / resScale[c];
                MPConstraint* row = probeB->MakeRowConstraint(rhs, rhs);
                if (bu[c] != nullptr) row->SetCoefficient(bu[c], 1.0);
                if (bDeltaIn[c] != nullptr) row->SetCoefficient(bDeltaIn[c], 1.0);
                for (const auto& [k, coeff] : rowNetTerms[c]) {
                    row->SetCoefficient(bx[k], coeff);
                }
                row->SetCoefficient(bs[c], -1.0);
            }

            for (size_t c = 0; c < numConeRes; ++c) {
                if (extractorsByCone[c].empty()) continue;
                const uint32_t resIdx = coneResources[c];
                if (inputUnlimited[resIdx]) continue;
                double maxCoeff = 1.0;
                for (size_t k : extractorsByCone[c]) {
                    auto it = candidates[k].out_amounts.find(resIdx);
                    if (it != candidates[k].out_amounts.end()) {
                        maxCoeff = std::max(maxCoeff, (it->second * candScale[k]) / resScale[c]);
                    }
                }
                const double invScale = 1.0 / maxCoeff;
                const double rhs = (inputCap[resIdx] / resScale[c]) * invScale;
                MPConstraint* capRow = probeB->MakeRowConstraint(-kInf, rhs);
                if (bu[c] != nullptr) capRow->SetCoefficient(bu[c], invScale);
                for (size_t k : extractorsByCone[c]) {
                    auto it = candidates[k].out_amounts.find(resIdx);
                    if (it != candidates[k].out_amounts.end() && it->second > kZeroEps) {
                        capRow->SetCoefficient(bx[k], ((it->second * candScale[k]) / resScale[c]) * invScale);
                    }
                }
            }

            auto* objB = probeB->MutableObjective();
            objB->SetOptimizationDirection(false);
            for (size_t c = 0; c < numConeRes; ++c) {
                const uint32_t resIdx = coneResources[c];
                const double wNorm = resourceNormWeight(resIdx);
                if (bDeltaIn[c] != nullptr) {
                    const double mult = (availInput[resIdx] && !inputUnlimited[resIdx]) ? 1.0 : 10.0;
                    objB->SetCoefficient(bDeltaIn[c], mult * wNorm * resScale[c]);
                }
                if (bDeltaByp[c] != nullptr) {
                    objB->SetCoefficient(bDeltaByp[c], 100.0 * wNorm * resScale[c]);
                }
            }
            for (size_t k = 0; k < numCands; ++k) {
                objB->SetCoefficient(bx[k], 1e-5 * candMachFactor[k]);
            }

            if (solveGlopWithRetry(*probeB) == MPSolver::OPTIMAL) {
                probeBSolved = true;
                for (size_t c = 0; c < numConeRes; ++c) {
                    const uint32_t resIdx = coneResources[c];
                    const std::string& rid = pkg->resources[resIdx].id;
                    const std::string rName = resourceDisplayName(*pkg, rid);

                    if (bDeltaIn[c] != nullptr) {
                        const double deficit = bDeltaIn[c]->solution_value() * resScale[c];
                        if (deficit > 1e-7) {
                            GeneratorDiagnostic diag;
                            if (availInput[resIdx] && !inputUnlimited[resIdx]) {
                                const double neededTotal = inputCap[resIdx] + deficit;
                                const std::string deficitStr =
                                    formatResourceRate(*pkg, rid, deficit, displayUnit, req.display_precision);
                                const std::string neededStr =
                                    formatResourceRate(*pkg, rid, neededTotal, displayUnit, req.display_precision);
                                const std::string capStr =
                                    formatResourceRate(*pkg, rid, inputCap[resIdx], displayUnit, req.display_precision);
                                diag.summary = "Need +" + deficitStr + " more " + rName +
                                               " (total " + neededStr + " vs limit " + capStr + ").";
                                diag.fixes.push_back(GeneratorFixAction{
                                    GeneratorFixKind::RaiseInputLimit,
                                    rid,
                                    "Raise " + rName + " limit to " + neededStr,
                                    neededTotal
                                });
                            } else {
                                const std::string neededStr =
                                    formatResourceRate(*pkg, rid, deficit, displayUnit, req.display_precision);
                                diag.summary = "Requires " + neededStr + " of " + rName + " (currently disabled).";
                                diag.fixes.push_back(GeneratorFixAction{
                                    GeneratorFixKind::EnableInputResource,
                                    rid,
                                    "Enable '" + rName + "'",
                                    deficit
                                });
                            }
                            result.infeasibility.diagnostics.push_back(std::move(diag));
                        }
                    }

                    if (bDeltaByp[c] != nullptr) {
                        const double excess = bDeltaByp[c]->solution_value() * resScale[c];
                        if (excess > 1e-7) {
                            const std::string excessStr =
                                formatResourceRate(*pkg, rid, excess, displayUnit, req.display_precision);
                            GeneratorDiagnostic diag;
                            diag.summary = "Unavoidable byproduct " + rName + " (" + excessStr +
                                           ") has no enabled consumer or sink under 'Forbid Excess'.";
                            diag.fixes.push_back(GeneratorFixAction{
                                GeneratorFixKind::AllowByproductExcess,
                                {},
                                "Allow byproduct excess",
                                0.0
                            });
                            if (!req.allow_disposal_sinks && !index.disposalRecipesFor(resIdx).empty()) {
                                diag.fixes.push_back(GeneratorFixAction{
                                    GeneratorFixKind::EnableDisposalSinks,
                                    {},
                                    "Enable disposal sinks",
                                    0.0
                                });
                            }
                            result.infeasibility.diagnostics.push_back(std::move(diag));
                        }
                    }
                }
            }
        }

        // Tier 3: Conflict summary fallback if Probe B failed or produced no concrete explanation
        if (result.infeasibility.diagnostics.empty() || !probeBSolved) {
            result.infeasibility.tier = 3;
            auto probeC = createGlopSolver("GenProbeC");
            std::vector<MPVariable*> cx(numCands, nullptr);
            for (size_t k = 0; k < numCands; ++k) {
                cx[k] = probeC->MakeNumVar(0.0, kInf, "x_" + std::to_string(k));
            }
            std::vector<MPVariable*> cu(numConeRes, nullptr);
            std::vector<MPVariable*> cs(numConeRes, nullptr);
            std::vector<MPVariable*> cPos(numConeRes, nullptr);
            std::vector<MPVariable*> cNeg(numConeRes, nullptr);

            for (size_t c = 0; c < numConeRes; ++c) {
                const uint32_t resIdx = coneResources[c];
                if (hasExternalVar[c]) {
                    const double ub = inputUnlimited[resIdx] ? kInf : (inputCap[resIdx] / resScale[c]);
                    cu[c] = probeC->MakeNumVar(0.0, ub, "u_" + std::to_string(c));
                }
                const auto [csLb, csUb] = sBoundsForSlot(c, /*enforceCoProdFloor=*/false);
                cs[c] = probeC->MakeNumVar(csLb, csUb, "s_" + std::to_string(c));
                cPos[c] = probeC->MakeNumVar(0.0, kInf, "ep_" + std::to_string(c));
                cNeg[c] = probeC->MakeNumVar(0.0, kInf, "en_" + std::to_string(c));

                const double rhs = demandByCone[c] / resScale[c];
                MPConstraint* row = probeC->MakeRowConstraint(rhs, rhs);
                if (cu[c] != nullptr) row->SetCoefficient(cu[c], 1.0);
                for (const auto& [k, coeff] : rowNetTerms[c]) {
                    row->SetCoefficient(cx[k], coeff);
                }
                row->SetCoefficient(cs[c], -1.0);
                row->SetCoefficient(cPos[c], 1.0);
                row->SetCoefficient(cNeg[c], -1.0);
            }

            auto* objC = probeC->MutableObjective();
            objC->SetOptimizationDirection(false);
            for (size_t c = 0; c < numConeRes; ++c) {
                objC->SetCoefficient(cPos[c], 1.0);
                objC->SetCoefficient(cNeg[c], 1.0);
            }

            std::vector<std::string> conflictingNames;
            if (solveGlopWithRetry(*probeC) == MPSolver::OPTIMAL) {
                for (size_t c = 0; c < numConeRes; ++c) {
                    const double err = (cPos[c]->solution_value() + cNeg[c]->solution_value()) * resScale[c];
                    if (err > 1e-7) {
                        conflictingNames.push_back(resourceDisplayName(*pkg, pkg->resources[coneResources[c]].id));
                    }
                }
            }

            GeneratorDiagnostic diag;
            diag.summary = "No feasible production plan satisfies all constraints simultaneously.";
            if (!conflictingNames.empty()) {
                diag.detail = "Conflicting resource balance on: ";
                for (size_t i = 0; i < std::min<size_t>(conflictingNames.size(), 8); ++i) {
                    if (i > 0) diag.detail += ", ";
                    diag.detail += conflictingNames[i];
                }
            }
            if (req.byproduct_policy == GeneratorByproductPolicy::ForbidExcess ||
                !req.forbid_excess_resources.empty()) {
                diag.fixes.push_back(GeneratorFixAction{
                    GeneratorFixKind::AllowByproductExcess, {}, "Allow byproduct excess", 0.0
                });
            }
            result.infeasibility.diagnostics.push_back(std::move(diag));
        }

        result.stats.lp_time_ms = std::max(0.0, accumLpMs + absl::ToDoubleMilliseconds(absl::Now() - tLpStart));
        finalizeTiming();
        return false;
    }

    if (st1 != MPSolver::OPTIMAL) {
        VLOG(1) << "ProductionGenerator: Stage 1 failed status=" << static_cast<int>(st1)
                << " balancedMachAlpha=" << balancedMachAlpha
                << " balancedPowerAlpha=" << balancedPowerAlpha
                << " stage1MaxCoeff=" << stage1MaxCoeff
                << " costRawMax=" << costRaw.maxAbsCoeff()
                << " costMachMax=" << costMach.maxAbsCoeff()
                << " costPowerMax=" << costPower.maxAbsCoeff();
        result.status = GeneratorStatus::Error;
        result.error_message = "GLOP LP Stage 1 failed with status " + std::to_string(static_cast<int>(st1)) + ".";
        result.stats.lp_time_ms = std::max(0.0, accumLpMs + absl::ToDoubleMilliseconds(absl::Now() - tLpStart));
        finalizeTiming();
        return false;
    }

    result.lp_primary_objective = stage1Obj;

    if (isCancelled(cancelFlag)) {
        result.status = GeneratorStatus::Cancelled;
        finalizeTiming();
        return false;
    }

    auto& solver = lpModel->solver;
    auto& xVars = lpModel->xVars;
    auto& uVars = lpModel->uVars;
    auto& sVars = lpModel->sVars;
    auto& stage1Terms = lpModel->stage1Terms;
    auto& stage2Terms = lpModel->stage2Terms;
    auto& termsPars = lpModel->termsPars;

    // Capture Stage 1 unscaled reduced costs before fixing/locking variables (used for lossless
    // budget-aware bound tightening in G11 Stage 3 MILP).
    rcStage1 = captureUnscaledReducedCosts(xVars, uVars, sVars, stage1MaxCoeff, stage1Obj);

    // Snapshot verified OPTIMAL primal values (both scaled LP space and unscaled physical rates)
    // so tie-break stages and MILP warm-start / fallback always have a verified feasible solution.
    xScaledSol.assign(numCands, 0.0);
    uScaledSol.assign(numConeRes, 0.0);
    sScaledSol.assign(numConeRes, 0.0);

    auto snapshotScaledSolution = [&]() {
        for (size_t k = 0; k < numCands; ++k) xScaledSol[k] = cleanScaledVal(xVars[k]);
        for (size_t c = 0; c < numConeRes; ++c) {
            uScaledSol[c] = cleanScaledVal(uVars[c]);
            sScaledSol[c] = cleanScaledVal(sVars[c]);
        }
    };

    auto evalVarSnapshotResidual = [&]() -> double {
        std::vector<double> tx(numCands, 0.0);
        std::vector<double> tu(numConeRes, 0.0);
        std::vector<double> ts(numConeRes, 0.0);
        for (size_t k = 0; k < numCands; ++k) tx[k] = cleanScaledVal(xVars[k]);
        for (size_t c = 0; c < numConeRes; ++c) {
            tu[c] = cleanScaledVal(uVars[c]);
            ts[c] = cleanScaledVal(sVars[c]);
        }
        return maxMassBalanceRelResidual(tx, tu, ts);
    };

    auto evalVarSnapshotStage1 = [&]() -> double {
        std::vector<double> tx(numCands, 0.0);
        std::vector<double> tu(numConeRes, 0.0);
        std::vector<double> ts(numConeRes, 0.0);
        for (size_t k = 0; k < numCands; ++k) tx[k] = cleanScaledVal(xVars[k]);
        for (size_t c = 0; c < numConeRes; ++c) {
            tu[c] = cleanScaledVal(uVars[c]);
            ts[c] = cleanScaledVal(sVars[c]);
        }
        return costStage1.evaluate(tx, tu, ts);
    };

    snapshotScaledSolution();

    // Collect proven zero variables BEFORE mutating the model (keeps sync_status_ valid),
    // build lock1 while all candidate UBs are still positive, THEN apply SetUB(0.0).
    std::vector<MPVariable*> s1ZeroVars;
    if (!stage1UsedRelaxedFeasTol) {
        s1ZeroVars = collectZeroVariablesByReducedCost(
            xVars, uVars, sVars, std::max(1.0, std::abs(solver->Objective().Value())), 1e-9);
    }
    const double stage1LockObj = std::max(stage1Obj, costStage1.evaluate(xScaledSol, uScaledSol, sScaledSol));
    StageLockHandle lock1 = lockMinimizeStage(*solver, stage1Terms, stage1LockObj);
    lock1.fixed_zero_vars = applyZeroVariableFixes(s1ZeroVars);
    // In MinimizeStrict + CoProduct mode, Stage 1 (costByp) already drove recyclable
    // intermediates into cost-exempt CoProduct slots; lock their harvested floor before Stage 2.
    if (isStrictByproductStage1 && hasCoProductTargets && fixedTargetCount > 0 && !coProductHarvestLocked) {
        coProductFloorScaled.assign(numConeRes, 0.0);
        for (size_t c = 0; c < numConeRes; ++c) {
            if (!isCoProductTargetRes[coneResources[c]] || sVars[c] == nullptr) continue;
            const double sv = sScaledSol[c];
            if (std::isfinite(sv) && sv > kScaledZeroEps) {
                coProductFloorScaled[c] = sv * (1.0 - 1e-6);
                sVars[c]->SetLB(coProductFloorScaled[c]);
            }
        }
        coProductHarvestLocked = true;
    }
    StageLockHandle lock2;
    stage2Obj = 0.0;
    unguardedStage2BypVal = 0.0;
    stage2Optimal = false;
    stage2UsedRelaxedFeasTol = false;
    rcStage2 = CapturedReducedCosts{};

    applyAllowWithPenaltyStage2Guard =
        !stage2Terms.empty() &&
        !isStrictByproductStage1 &&
        req.byproduct_policy == GeneratorByproductPolicy::AllowWithPenalty &&
        req.objective == GeneratorObjectiveKind::MinimizeRawInputs &&
        !customIncludesByproducts;

    auto makeTempUpperRow = [&](const LinearCost& lc, double ub) -> MPConstraint* {
        double maxAbs = 0.0;
        bool allNonNeg = true;
        for (size_t k = 0; k < numCands; ++k) {
            if (xVars[k] != nullptr && xVars[k]->ub() > 0.0 && std::isfinite(lc.x[k]) && lc.x[k] != 0.0) {
                maxAbs = std::max(maxAbs, std::abs(lc.x[k]));
                if (lc.x[k] < 0.0 || xVars[k]->lb() < 0.0) allNonNeg = false;
            }
        }
        for (size_t c = 0; c < numConeRes; ++c) {
            if (uVars[c] != nullptr && uVars[c]->ub() > 0.0 && std::isfinite(lc.u[c]) && lc.u[c] != 0.0) {
                maxAbs = std::max(maxAbs, std::abs(lc.u[c]));
                if (lc.u[c] < 0.0 || uVars[c]->lb() < 0.0) allNonNeg = false;
            }
            if (sVars[c] != nullptr && sVars[c]->ub() > 0.0 && std::isfinite(lc.s[c]) && lc.s[c] != 0.0) {
                maxAbs = std::max(maxAbs, std::abs(lc.s[c]));
                if (lc.s[c] < 0.0 || sVars[c]->lb() < 0.0) allNonNeg = false;
            }
        }
        if (maxAbs <= 0.0 || !std::isfinite(ub)) return nullptr;
        const double invScale = (allNonNeg && ub > 1e-12) ? (1.0 / ub) : (1.0 / maxAbs);
        constexpr double kMinScaledCoeff = 1e-12;
        MPConstraint* row = solver->MakeRowConstraint(-kInf, ub * invScale);
        for (size_t k = 0; k < numCands; ++k) {
            if (xVars[k] != nullptr && xVars[k]->ub() > 0.0 && std::isfinite(lc.x[k]) && lc.x[k] != 0.0) {
                const double sc = lc.x[k] * invScale;
                if (std::abs(sc) > kMinScaledCoeff) row->SetCoefficient(xVars[k], sc);
            }
        }
        for (size_t c = 0; c < numConeRes; ++c) {
            if (uVars[c] != nullptr && uVars[c]->ub() > 0.0 && std::isfinite(lc.u[c]) && lc.u[c] != 0.0) {
                const double sc = lc.u[c] * invScale;
                if (std::abs(sc) > kMinScaledCoeff) row->SetCoefficient(uVars[c], sc);
            }
            if (sVars[c] != nullptr && sVars[c]->ub() > 0.0 && std::isfinite(lc.s[c]) && lc.s[c] != 0.0) {
                const double sc = lc.s[c] * invScale;
                if (std::abs(sc) > kMinScaledCoeff) row->SetCoefficient(sVars[c], sc);
            }
        }
        return row;
    };

    if (!stage2Terms.empty()) {
        LpTerms activeStage2Terms = stage2Terms;
        std::vector<MPConstraint*> tempS2Guards;
        if (applyAllowWithPenaltyStage2Guard) {
            const double mAtS1 = costMach.evaluate(xScaledSol, uScaledSol, sScaledSol);
            const double pAtS1 = costPower.empty() ? 0.0 : costPower.evaluate(xScaledSol, uScaledSol, sScaledSol);
            const double bypAtS1 = costByp.evaluate(xScaledSol, uScaledSol, sScaledSol);
            if (bypAtS1 > 1e-12) {
                LinearCost guardedStage2Cost = costStage2;
                const double maxGuardTerm = 1e3 * std::max(1.0, bypAtS1);
                const double wMachGuard = 0.05 * bypAtS1 / std::max(1.0, mAtS1);
                for (size_t k = 0; k < numCands; ++k) {
                    if (candidates[k].is_disposal) continue;
                    if (costMach.x[k] > 0.0 && std::isfinite(costMach.x[k])) {
                        guardedStage2Cost.x[k] += std::min(costMach.x[k] * wMachGuard, maxGuardTerm);
                    }
                }
                if (!costPower.empty() && pAtS1 > 1e-12) {
                    const double wPwrGuard = 0.05 * bypAtS1 / pAtS1;
                    for (size_t k = 0; k < numCands; ++k) {
                        if (candidates[k].is_disposal) continue;
                        if (costPower.x[k] > 0.0 && std::isfinite(costPower.x[k])) {
                            guardedStage2Cost.x[k] += std::min(costPower.x[k] * wPwrGuard, maxGuardTerm);
                        }
                    }
                }
                activeStage2Terms = bindLinearCost(guardedStage2Cost, xVars, uVars, sVars);
            }
            if (req.objective == GeneratorObjectiveKind::MinimizeRawInputs) {
                LinearCost nonDispMach = costMach;
                for (size_t k = 0; k < numCands; ++k) {
                    if (candidates[k].is_disposal) nonDispMach.x[k] = 0.0;
                }
                if (MPConstraint* gm = makeTempUpperRow(nonDispMach, std::max(2.0 * mAtS1, mAtS1 + 10.0))) {
                    tempS2Guards.push_back(gm);
                }
                if (!costPower.empty()) {
                    LinearCost nonDispPwr = costPower;
                    for (size_t k = 0; k < numCands; ++k) {
                        if (candidates[k].is_disposal) nonDispPwr.x[k] = 0.0;
                    }
                    if (MPConstraint* gp = makeTempUpperRow(nonDispPwr, std::max(2.0 * pAtS1, pAtS1 + 1e3))) {
                        tempS2Guards.push_back(gp);
                    }
                }
            }
        }

        auto isStageRetryStatus = [](MPSolver::ResultStatus st) {
            return st == MPSolver::ABNORMAL || st == MPSolver::INFEASIBLE ||
                   st == MPSolver::FEASIBLE || st == MPSolver::NOT_SOLVED;
        };
        double stage2MaxCoeff = 1.0;
        const bool preferFreshBasisAfterS1 = (s1ZeroVars.size() > (numCands / 2));
        MPSolver::ResultStatus st2 = solveMinimizeStage(
            *solver, activeStage2Terms, stage2Obj, &stage2MaxCoeff,
            /*allowFeasTolRelaxOnInfeasible=*/false, /*maxTotalMs=*/1500,
            /*forceFreshBasis=*/preferFreshBasisAfterS1,
            &stage2UsedRelaxedFeasTol, &glopRetryHint);
        if (isStageRetryStatus(st2) &&
            (lock1.constraint != nullptr || !lock1.fixed_zero_vars.empty())) {
            lock1.relax(1e-5, 1e-9);
            st2 = solveMinimizeStage(
                *solver, activeStage2Terms, stage2Obj, &stage2MaxCoeff,
                /*allowFeasTolRelaxOnInfeasible=*/true, /*maxTotalMs=*/1000, /*forceFreshBasis=*/true,
                &stage2UsedRelaxedFeasTol, &glopRetryHint);
        }
        if (isStageRetryStatus(st2) &&
            (lock1.constraint != nullptr || !lock1.fixed_zero_vars.empty())) {
            lock1.relax(1e-4, 1e-7);
            st2 = solveMinimizeStage(
                *solver, activeStage2Terms, stage2Obj, &stage2MaxCoeff,
                /*allowFeasTolRelaxOnInfeasible=*/true, /*maxTotalMs=*/1000, /*forceFreshBasis=*/true,
                &stage2UsedRelaxedFeasTol, &glopRetryHint);
        }
        if (st2 == MPSolver::OPTIMAL) {
            const double s2Res = stage2UsedRelaxedFeasTol ? evalVarSnapshotResidual() : 0.0;
            const double s2Stage1 = evalVarSnapshotStage1();
            const double s1Cap = stage1LockObj * (1.0 + 2e-4) + 1e-6;
            const bool acceptS2Snap = (!stage2UsedRelaxedFeasTol || s2Res <= 1e-6) && (s2Stage1 <= s1Cap);
            if (acceptS2Snap) {
                stage2Optimal = true;
                rcStage2 = captureUnscaledReducedCosts(xVars, uVars, sVars, stage2MaxCoeff, stage2Obj);
                snapshotScaledSolution();
                unguardedStage2BypVal = applyAllowWithPenaltyStage2Guard
                    ? costByp.evaluate(xScaledSol, uScaledSol, sScaledSol)
                    : stage2Obj;
            } else {
                LOG(WARNING) << "ProductionGenerator: GLOP LP Stage 2 rejected (res=" << s2Res
                             << ", stage1=" << s2Stage1 << " > cap=" << s1Cap
                             << "); keeping prior snapshot.";
            }
            if (acceptS2Snap && !stage2UsedRelaxedFeasTol) {
                double evalStage2OnSnap = 0.0;
                for (const auto& [var, coeff] : activeStage2Terms) {
                    if (var != nullptr && std::isfinite(coeff) && coeff != 0.0) {
                        evalStage2OnSnap += coeff * cleanScaledVal(var);
                    }
                }
                const double stage2LockObj = std::max(stage2Obj, evalStage2OnSnap);
                const std::vector<MPVariable*> s2ZeroVars = collectZeroVariablesByReducedCost(
                    xVars, uVars, sVars, std::max(1.0, std::abs(solver->Objective().Value())), 1e-9);
                lock2 = lockMinimizeStage(*solver, activeStage2Terms, stage2LockObj);
                lock2.fixed_zero_vars = applyZeroVariableFixes(s2ZeroVars);
            }
        } else {
            LOG(WARNING) << "ProductionGenerator: GLOP LP Stage 2 returned status "
                         << static_cast<int>(st2) << "; keeping Stage 1 optimal solution.";
        }
        for (MPConstraint* gm : tempS2Guards) {
            gm->Clear();
            gm->SetBounds(-kInf, kInf);
        }
    }

    if (isCancelled(cancelFlag)) {
        result.status = GeneratorStatus::Cancelled;
        finalizeTiming();
        return false;
    }

    // Run continuous LP Stage 3 (parsimony & tie-break) as baseline / MILP warm-start hint.
    // Re-anchor Stage 3 x-weights to the active Stage 1/2 scale so extreme unused candScale
    // outliers cannot crush tie-break coefficients below GLOP's dual tolerance.
    double activeRefXPars = 0.0;
    for (size_t k = 0; k < numCands; ++k) {
        if (xScaledSol[k] > kScaledZeroEps) {
            const double rp = (candidates[k].craft_time_s + candPrefPenalty[k]) * candScale[k];
            if (rp > activeRefXPars && std::isfinite(rp)) activeRefXPars = rp;
        }
    }
    LpTerms stage3ParsTerms;
    const LpTerms* activeParsTerms = &termsPars;
    if (activeRefXPars > 1e-30 && std::isfinite(activeRefXPars)) {
        stage3ParsTerms.reserve(termsPars.size());
        for (size_t k = 0; k < numCands; ++k) {
            if (xVars[k] == nullptr) continue;
            const double rp = (candidates[k].craft_time_s + candPrefPenalty[k]) * candScale[k];
            if (rp > 0.0 && std::isfinite(rp)) {
                stage3ParsTerms.emplace_back(xVars[k], std::clamp(rp / activeRefXPars, 1e-5, 1e4));
            }
        }
        for (size_t c = 0; c < numConeRes; ++c) {
            if (uVars[c] != nullptr && costPars.u[c] != 0.0 && std::isfinite(costPars.u[c])) {
                stage3ParsTerms.emplace_back(uVars[c], costPars.u[c]);
            }
            if (sVars[c] != nullptr && costPars.s[c] != 0.0 && std::isfinite(costPars.s[c])) {
                stage3ParsTerms.emplace_back(sVars[c], costPars.s[c]);
            }
        }
        activeParsTerms = &stage3ParsTerms;
    }

    auto isStage3RetryStatus = [](MPSolver::ResultStatus st) {
        return st == MPSolver::ABNORMAL || st == MPSolver::INFEASIBLE ||
               st == MPSolver::FEASIBLE || st == MPSolver::NOT_SOLVED;
    };
    double stage3Obj = 0.0;
    bool stage3UsedRelaxedFeasTol = false;
    MPSolver::ResultStatus st3 = solveMinimizeStage(
        *solver, *activeParsTerms, stage3Obj, nullptr,
        /*allowFeasTolRelaxOnInfeasible=*/false, /*maxTotalMs=*/1500,
        /*forceFreshBasis=*/false,
        &stage3UsedRelaxedFeasTol, &glopRetryHint);
    if (isStage3RetryStatus(st3) &&
        (lock1.constraint != nullptr || lock2.constraint != nullptr ||
         !lock1.fixed_zero_vars.empty() || !lock2.fixed_zero_vars.empty())) {
        const double s3Lock1Rel2 = std::max(1e-5, std::min(1e-4, lock1.relaxed_rel_tol * 5.0));
        const double s3Lock1Abs2 = (s3Lock1Rel2 > 1e-5) ? 1e-8 : 1e-9;
        lock1.relax(s3Lock1Rel2, s3Lock1Abs2);
        lock2.relax(1e-5, 1e-9);
        st3 = solveMinimizeStage(
            *solver, *activeParsTerms, stage3Obj, nullptr,
            /*allowFeasTolRelaxOnInfeasible=*/true, /*maxTotalMs=*/1000, /*forceFreshBasis=*/true,
            &stage3UsedRelaxedFeasTol, &glopRetryHint);
    }
    if (isStage3RetryStatus(st3) &&
        (lock1.constraint != nullptr || lock2.constraint != nullptr ||
         !lock1.fixed_zero_vars.empty() || !lock2.fixed_zero_vars.empty())) {
        lock1.relax(1e-4, 1e-7);
        lock2.relax(1e-4, 1e-7);
        st3 = solveMinimizeStage(
            *solver, *activeParsTerms, stage3Obj, nullptr,
            /*allowFeasTolRelaxOnInfeasible=*/true, /*maxTotalMs=*/1000, /*forceFreshBasis=*/true,
            &stage3UsedRelaxedFeasTol, &glopRetryHint);
    }
    if (st3 == MPSolver::OPTIMAL) {
        const double s3Res = stage3UsedRelaxedFeasTol ? evalVarSnapshotResidual() : 0.0;
        const double s3Stage1 = evalVarSnapshotStage1();
        const double s1Cap = stage1LockObj * (1.0 + 2e-4) + 1e-6;
        if ((!stage3UsedRelaxedFeasTol || s3Res <= 1e-6) && (s3Stage1 <= s1Cap)) {
            snapshotScaledSolution();
        } else {
            LOG(WARNING) << "ProductionGenerator: GLOP LP Stage 3 rejected (res=" << s3Res
                         << ", stage1=" << s3Stage1 << " > cap=" << s1Cap
                         << "); keeping prior snapshot.";
        }
    } else {
        LOG(WARNING) << "ProductionGenerator: GLOP LP Stage 3 returned status "
                     << static_cast<int>(st3) << "; keeping prior stage optimal solution.";
    }

    const absl::Time tLpEnd = absl::Now();
    result.stats.lp_time_ms = std::max(0.0, accumLpMs + absl::ToDoubleMilliseconds(tLpEnd - tLpStart));

    // Pure-LP reference value for the primary objective (used for overhead telemetry)
    lpBasePrimaryObj = isStrictByproductStage1
        ? (stage2Optimal ? stage2Obj : costPrimary.evaluate(xScaledSol, uScaledSol, sScaledSol))
        : (isDiscretePrimary ? costMach.evaluate(xScaledSol, uScaledSol, sScaledSol) : stage1Obj);
    result.lp_stage1_objective = lpBasePrimaryObj;

    if (isCancelled(cancelFlag)) {
        result.status = GeneratorStatus::Cancelled;
        finalizeTiming();
        return false;
    }

    return true;
}

} // namespace generator_detail

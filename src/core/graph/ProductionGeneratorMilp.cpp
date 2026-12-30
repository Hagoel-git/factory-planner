#include "core/graph/ProductionGeneratorLpInternal.h"

#include <absl/log/log.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <queue>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/data/NodeEvaluator.h"
#include "ortools/linear_solver/linear_solver.h"
#include "ortools/linear_solver/linear_solver.pb.h"
#include "ortools/linear_solver/solve_mp_model.h"

namespace generator_detail {

namespace {

using operations_research::MPConstraint;
using operations_research::MPSolver;
using operations_research::MPSolverParameters;
using operations_research::MPVariable;

struct MilpSolverChoice {
    std::unique_ptr<MPSolver> solver;
    std::string backend_name;
    MPSolver::OptimizationProblemType type = MPSolver::HIGHS_MIXED_INTEGER_PROGRAMMING;
    std::string scip_params;
    int time_limit_ms = 1000;
};

enum class MilpModelSize : uint8_t {
    Small,    // <= 250 candidates (full SCIP presolve & heuristics)
    Narrowed, // Pre-narrowed two-stage MILP (<= 160 binaries from a large cone): fast presolve, no hang-prone plugins
    Large     // > 250 binaries in a single MILP: aggressive presolve/heuristic cap
};

MilpSolverChoice createMilpSolver(
    const char* name,
    int timeLimitMs,
    MilpModelSize modelSize,
    double feasTol = 1e-8,
    bool safeNumerics = false,
    int maxNodes = -1,
    int stallNodes = -1) {
    struct CandidateBackend {
        MPSolver::OptimizationProblemType type;
        const char* label;
    };
    // Prefer SCIP -> CBC -> HIGHS: in OR-Tools 9.14, SCIP natively supports SetTimeLimit,
    // SuppressOutput, RELATIVE_MIP_GAP, and SetHint, whereas MPSolver::HIGHS ignores
    // SetTimeLimit/SuppressOutput and crashes on SetHint.
    static constexpr CandidateBackend kBackends[] = {
        {MPSolver::SCIP_MIXED_INTEGER_PROGRAMMING,  "SCIP"},
        {MPSolver::CBC_MIXED_INTEGER_PROGRAMMING,   "CBC"},
        {MPSolver::HIGHS_MIXED_INTEGER_PROGRAMMING, "HIGHS"},
    };
    for (const auto& b : kBackends) {
        if (!MPSolver::SupportsProblemType(b.type)) {
            continue;
        }
        // When SCIP is selected, solveMilpSubset exports a canonicalized MPModelProto and calls
        // SolveMPModel(), which instantiates SCIP internally. Use lightweight GLOP as the staging
        // container so we do not pay for a redundant unused SCIPcreate() + plugin load.
        const MPSolver::OptimizationProblemType containerType =
            (b.type == MPSolver::SCIP_MIXED_INTEGER_PROGRAMMING &&
             MPSolver::SupportsProblemType(MPSolver::GLOP_LINEAR_PROGRAMMING))
                ? MPSolver::GLOP_LINEAR_PROGRAMMING
                : b.type;
        auto solver = std::make_unique<MPSolver>(name, containerType);
        if (!solver) {
            continue;
        }
        solver->SuppressOutput();
        const int clampedTimeLimitMs = std::clamp(timeLimitMs, 50, 60000);
        solver->SetTimeLimit(absl::Milliseconds(clampedTimeLimitMs));
        if (b.type == MPSolver::SCIP_MIXED_INTEGER_PROGRAMMING) {
            // Keep primal feasibility tight (prevents Big-M trickle flow), enforce wall-clock
            // timing, pin random seed shift, and on large/narrowed models disable quadratic/
            // uninterruptible presolvers and heavy sub-SCIP heuristics that can blow past time.
            char feasBuf[32];
            char epsBuf[32];
            std::snprintf(feasBuf, sizeof(feasBuf), "%.1e", feasTol);
            std::snprintf(epsBuf, sizeof(epsBuf), "%.1e", std::min(1e-9, feasTol * 0.1));
            std::string scipParams =
                std::string("timing/clocktype = 2\nrandomization/randomseedshift = 0\nnumerics/feastol = ") +
                feasBuf + "\nnumerics/epsilon = " + epsBuf +
                (safeNumerics
                     ? "\nseparating/maxroundsroot = 0\nseparating/maxrounds = 0\n"
                     : (modelSize == MilpModelSize::Small
                            ? "\nseparating/maxroundsroot = 3\nseparating/maxrounds = 2\n"
                            : "\nseparating/maxroundsroot = 3\nseparating/maxrounds = 0\n"));
            if (maxNodes > 0) {
                scipParams += "limits/totalnodes = " + std::to_string(maxNodes) + "\n";
            }
            if (stallNodes > 0) {
                scipParams += "limits/stallnodes = " + std::to_string(stallNodes) + "\n";
            }
            if (safeNumerics) {
                scipParams +=
                    "presolving/maxrounds = 2\n"
                    "presolving/domcol/maxrounds = 0\n"
                    "presolving/sparsify/maxrounds = 0\n"
                    "propagating/probing/maxprerounds = 0\n"
                    "propagating/probing/freq = -1\n"
                    "heuristics/rens/freq = -1\n"
                    "heuristics/rins/freq = -1\n"
                    "heuristics/dins/freq = -1\n"
                    "heuristics/alns/freq = -1\n"
                    "heuristics/gins/freq = -1\n"
                    "heuristics/crossover/freq = -1\n"
                    "heuristics/localbranching/freq = -1\n"
                    "heuristics/subnlp/freq = -1\n"
                    "heuristics/undercover/freq = -1\n"
                    "heuristics/vbounds/freq = -1\n"
                    "heuristics/feaspump/freq = -1\n";
            } else if (modelSize == MilpModelSize::Narrowed) {
                scipParams +=
                    "presolving/maxrounds = 6\n"
                    "presolving/domcol/maxrounds = 0\n"
                    "presolving/sparsify/maxrounds = 0\n"
                    "propagating/probing/maxprerounds = 1\n"
                    "propagating/probing/freq = -1\n"
                    "heuristics/rens/freq = -1\n"
                    "heuristics/rins/freq = -1\n"
                    "heuristics/dins/freq = -1\n"
                    "heuristics/alns/freq = -1\n"
                    "heuristics/gins/freq = -1\n"
                    "heuristics/crossover/freq = -1\n"
                    "heuristics/localbranching/freq = -1\n"
                    "heuristics/subnlp/freq = -1\n"
                    "heuristics/undercover/freq = -1\n"
                    "heuristics/vbounds/freq = -1\n"
                    "heuristics/feaspump/freq = -1\n";
            } else if (modelSize == MilpModelSize::Large) {
                scipParams +=
                    "presolving/maxrounds = 3\n"
                    "presolving/domcol/maxrounds = 0\n"
                    "presolving/sparsify/maxrounds = 0\n"
                    "propagating/probing/maxprerounds = 0\n"
                    "propagating/probing/freq = -1\n"
                    "heuristics/rens/freq = -1\n"
                    "heuristics/rins/freq = -1\n"
                    "heuristics/dins/freq = -1\n"
                    "heuristics/alns/freq = -1\n"
                    "heuristics/gins/freq = -1\n"
                    "heuristics/crossover/freq = -1\n"
                    "heuristics/localbranching/freq = -1\n"
                    "heuristics/subnlp/freq = -1\n"
                    "heuristics/undercover/freq = -1\n"
                    "heuristics/vbounds/freq = -1\n"
                    "heuristics/feaspump/freq = -1\n";
            }
            if (!scipParams.empty() && scipParams.back() != '\n') {
                scipParams.push_back('\n');
            }
            if (containerType == MPSolver::SCIP_MIXED_INTEGER_PROGRAMMING) {
                solver->SetSolverSpecificParametersAsString(scipParams);
            }
            return MilpSolverChoice{
                std::move(solver), b.label, b.type, scipParams, clampedTimeLimitMs};
        }
        return MilpSolverChoice{std::move(solver), b.label, b.type, {}, clampedTimeLimitMs};
    }
    return MilpSolverChoice{nullptr, "LP", MPSolver::GLOP_LINEAR_PROGRAMMING};
}

void addLinearUpperBoundRow(
    MPSolver& solver,
    const LinearCost& cost,
    const std::vector<MPVariable*>& xVars,
    const std::vector<MPVariable*>& uVars,
    const std::vector<MPVariable*>& sVars,
    double upperBound,
    const std::vector<double>* xColScale = nullptr,
    const std::vector<double>* uColScale = nullptr,
    const std::vector<double>* sColScale = nullptr) {
    // Compute row scale strictly over materialized variables present in this sub-model so
    // unused outlier candidates (e.g. 1e12-scaled recipes excluded from MILP/polish) cannot
    // crush active coefficients below kMinScaledRowCoeff.
    double maxAbs = 0.0;
    bool allNonNeg = true;
    for (size_t k = 0; k < cost.x.size() && k < xVars.size(); ++k) {
        if (xVars[k] != nullptr && std::isfinite(cost.x[k]) && cost.x[k] != 0.0) {
            const double sc = (xColScale && k < xColScale->size()) ? (*xColScale)[k] : 1.0;
            const double eff = cost.x[k] * sc;
            if (std::isfinite(eff) && eff != 0.0) {
                maxAbs = std::max(maxAbs, std::abs(eff));
                if (eff < 0.0 || xVars[k]->lb() < 0.0) allNonNeg = false;
            }
        }
    }
    for (size_t c = 0; c < cost.u.size() && c < uVars.size(); ++c) {
        if (uVars[c] != nullptr && std::isfinite(cost.u[c]) && cost.u[c] != 0.0) {
            const double sc = (uColScale && c < uColScale->size()) ? (*uColScale)[c] : 1.0;
            const double eff = cost.u[c] * sc;
            if (std::isfinite(eff) && eff != 0.0) {
                maxAbs = std::max(maxAbs, std::abs(eff));
                if (eff < 0.0 || uVars[c]->lb() < 0.0) allNonNeg = false;
            }
        }
    }
    for (size_t c = 0; c < cost.s.size() && c < sVars.size(); ++c) {
        if (sVars[c] != nullptr && std::isfinite(cost.s[c]) && cost.s[c] != 0.0) {
            const double sc = (sColScale && c < sColScale->size()) ? (*sColScale)[c] : 1.0;
            const double eff = cost.s[c] * sc;
            if (std::isfinite(eff) && eff != 0.0) {
                maxAbs = std::max(maxAbs, std::abs(eff));
                if (eff < 0.0 || sVars[c]->lb() < 0.0) allNonNeg = false;
            }
        }
    }
    if (maxAbs <= 0.0 || !std::isfinite(upperBound)) {
        return;
    }
    // When all materialized coefficients and variables are non-negative and the budget RHS is
    // non-tiny, normalize the row so RHS == 1.0 while capping matrix coefficients at <= 1e6.
    const double invScale = (allNonNeg && upperBound > 1e-12)
        ? (1.0 / std::max(upperBound, maxAbs * 1e-6))
        : (1.0 / maxAbs);
    constexpr double kMinScaledRowCoeff = 1e-10;
    MPConstraint* row = solver.MakeRowConstraint(-MPSolver::infinity(), upperBound * invScale);
    for (size_t k = 0; k < cost.x.size() && k < xVars.size(); ++k) {
        if (xVars[k] != nullptr && std::isfinite(cost.x[k]) && cost.x[k] != 0.0) {
            const double xSc = (xColScale && k < xColScale->size()) ? (*xColScale)[k] : 1.0;
            const double sc = (cost.x[k] * xSc) * invScale;
            if (std::abs(sc) > kMinScaledRowCoeff) {
                row->SetCoefficient(xVars[k], sc);
            }
        }
    }
    for (size_t c = 0; c < cost.u.size() && c < uVars.size(); ++c) {
        if (uVars[c] != nullptr && std::isfinite(cost.u[c]) && cost.u[c] != 0.0) {
            const double uSc = (uColScale && c < uColScale->size()) ? (*uColScale)[c] : 1.0;
            const double sc = (cost.u[c] * uSc) * invScale;
            if (std::abs(sc) > kMinScaledRowCoeff) {
                row->SetCoefficient(uVars[c], sc);
            }
        }
    }
    for (size_t c = 0; c < cost.s.size() && c < sVars.size(); ++c) {
        if (sVars[c] != nullptr && std::isfinite(cost.s[c]) && cost.s[c] != 0.0) {
            const double sSc = (sColScale && c < sColScale->size()) ? (*sColScale)[c] : 1.0;
            const double sc = (cost.s[c] * sSc) * invScale;
            if (std::abs(sc) > kMinScaledRowCoeff) {
                row->SetCoefficient(sVars[c], sc);
            }
        }
    }
}

struct MilpSolveOutcome {
    MPSolver::ResultStatus status = MPSolver::NOT_SOLVED;
    std::string backend_name;
    bool backend_available = false;
    size_t binary_count = 0;
    double obj_value = std::numeric_limits<double>::infinity();
    std::vector<uint8_t> active_support;
    std::vector<uint8_t> trickle_support;
    std::vector<double> built_cap;
    std::vector<double> x_scaled;
    std::vector<double> u_scaled;
    std::vector<double> s_scaled;
};

// Strip only true numerical feasibility dust so degenerate simplex/MIP noise never spawns
// phantom 0-machine nodes, while never stripping legitimate trace-rate catalyst/fuel recipes
// or ResourceSources that an active recipe still consumes.
void stripDustFlow(GenerateContext& ctx) {
    const size_t numCands = ctx.candidates.size();
    const size_t numConeRes = ctx.coneResources.size();
    std::vector<double> grossFlowByCone(numConeRes, 0.0);
    for (size_t c = 0; c < numConeRes; ++c) {
        grossFlowByCone[c] =
            ctx.demandByCone[c] + (ctx.isCoProductTargetRes[ctx.coneResources[c]] ? ctx.sSol[c] : 0.0);
    }
    for (size_t k = 0; k < numCands; ++k) {
        if (ctx.xSol[k] <= 0.0) continue;
        for (const auto& [resIdx, amt] : ctx.candidates[k].in_amounts) {
            grossFlowByCone[static_cast<size_t>(ctx.resToConeSlot[resIdx])] += amt * ctx.xSol[k];
        }
        for (const auto& [resIdx, amt] : ctx.candidates[k].out_amounts) {
            grossFlowByCone[static_cast<size_t>(ctx.resToConeSlot[resIdx])] += amt * ctx.xSol[k];
        }
    }

    for (size_t k = 0; k < numCands; ++k) {
        if (ctx.xSol[k] <= 0.0) continue;
        const double mVal = ctx.xSol[k] * ctx.candidates[k].craft_time_s;
        const double maxFlow = ctx.xSol[k] * ctx.candMaxPortAmt[k];
        if (mVal <= kZeroEps && maxFlow <= kZeroEps) {
            ctx.xSol[k] = 0.0;
            continue;
        }
        if (ctx.candidates[k].is_disposal &&
            ctx.req.byproduct_policy != GeneratorByproductPolicy::ForbidExcess &&
            mVal < 1e-5) {
            double maxInGross = 1.0;
            for (const auto& [resIdx, _] : ctx.candidates[k].in_amounts) {
                maxInGross = std::max(maxInGross, grossFlowByCone[static_cast<size_t>(ctx.resToConeSlot[resIdx])]);
            }
            if (maxFlow <= 1e-7 * std::max(1e-12, maxInGross)) {
                ctx.xSol[k] = 0.0;
            }
            continue;
        }
        // Strip sub-micro-machine simplex dust whose flow is negligible (< 1e-7 relative, or
        // < 1e-7 absolute on non-target dust-only resources) on EVERY resource it touches, so
        // genuine trace-rate recipes carrying real demand are never dropped while phantom
        // ~1e-11-crafts/s feasibility noise cannot spawn unwired free-import nodes.
        if (mVal <= 1e-6) {
            bool allPortsNegligible = true;
            for (const auto& [resIdx, amt] : ctx.candidates[k].in_amounts) {
                const size_t c = static_cast<size_t>(ctx.resToConeSlot[resIdx]);
                const double flow = amt * ctx.xSol[k];
                const bool dustOnlyRes = !ctx.isTargetRes[resIdx] && grossFlowByCone[c] <= 1e-7;
                if (!dustOnlyRes && flow > 1e-7 * std::max(1e-12, grossFlowByCone[c])) {
                    allPortsNegligible = false;
                    break;
                }
            }
            if (allPortsNegligible) {
                for (const auto& [resIdx, amt] : ctx.candidates[k].out_amounts) {
                    const size_t c = static_cast<size_t>(ctx.resToConeSlot[resIdx]);
                    const double flow = amt * ctx.xSol[k];
                    const bool dustOnlyRes = !ctx.isTargetRes[resIdx] && grossFlowByCone[c] <= 1e-7;
                    if (!dustOnlyRes && flow > 1e-7 * std::max(1e-12, grossFlowByCone[c])) {
                        allPortsNegligible = false;
                        break;
                    }
                }
            }
            if (allPortsNegligible) {
                ctx.xSol[k] = 0.0;
            }
        }
    }
}

} // namespace

bool GenerateContext::runStage3bMilpAndPolish() {
    const size_t numCands = candidates.size();
    const size_t numConeRes = coneResources.size();
    const double kInf = MPSolver::infinity();
    const LinearCost& relPrimaryCost = relaxedPrimaryCost();

    // ------------------------------------------------------------------------
    // 3b. G11 — Discrete Simplicity & Node-Count MILP + Post-MILP GLOP Polish
    // ------------------------------------------------------------------------
    if (!req.enable_milp) {
        result.stats.milp_status = GeneratorMilpStatus::Skipped;
        result.stats.milp_solver_name = "DISABLED";
    } else if (numCands > 0) {
        const absl::Time tMilpStart = absl::Now();
        const double tau = std::clamp(req.simplicity_tolerance, 0.0, 0.5);
        const double lambda = std::clamp(req.milp_node_weight, 0.0, 1000.0);

        // Base upper bounds on u and s
        std::vector<double> uUbRc(numConeRes, 0.0);
        std::vector<double> sUbRc(numConeRes, 0.0);
        const bool lockOrphanZero = orphanGuardActive && (orphanMinObj <= kScaledZeroEps);
        for (size_t c = 0; c < numConeRes; ++c) {
            const uint32_t resIdx = coneResources[c];
            if (hasExternalVar[c]) {
                if (orphanGuardActive && c < orphanZeroLocked.size() && orphanZeroLocked[c]) {
                    uUbRc[c] = 0.0;
                } else {
                    uUbRc[c] = inputUnlimited[resIdx] ? kInf : (inputCap[resIdx] / resScale[c]);
                }
            }
            const auto [sLbRc, sUbValRc] = sBoundsForSlot(c, /*enforceCoProdFloor=*/true);
            (void)sLbRc;
            sUbRc[c] = sUbValRc;
        }

        std::vector<uint8_t> survivesX(numCands, 1);
        std::vector<double> xUbRc(numCands, kInf);
        for (size_t k = 0; k < numCands; ++k) {
            if (strictPerpetualBanRecs.count(candidates[k].recipe_idx) > 0) {
                survivesX[k] = 0;
                xUbRc[k] = 0.0;
            }
        }

        auto applyRcTightening = [&](
            const CapturedReducedCosts& rc,
            double budgetDelta,
            bool exactZeroFace) {
            if (!rc.valid) return;
            double maxAbsRc = 0.0;
            for (double v : rc.x) maxAbsRc = std::max(maxAbsRc, std::abs(v));
            for (double v : rc.u) maxAbsRc = std::max(maxAbsRc, std::abs(v));
            for (double v : rc.s) maxAbsRc = std::max(maxAbsRc, std::abs(v));
            if (maxAbsRc <= 1e-12 * rc.obj_scale) {
                return;
            }
            const double rcTol = std::max(1e-9 * rc.obj_scale, 1e-6 * maxAbsRc);
            for (size_t k = 0; k < numCands; ++k) {
                if (!survivesX[k] || xScaledSol[k] > kScaledZeroEps) continue;
                if (rc.x[k] <= rcTol) continue;
                if (exactZeroFace) {
                    survivesX[k] = 0;
                } else {
                    const double ub = (budgetDelta * 1.02) / rc.x[k];
                    const double machUb = candMachFactor[k] * ub;
                    const double flowUb = (ub * candScale[k]) * candMaxPortAmt[k];
                    if (machUb < 1e-7 && flowUb < 1e-7) {
                        survivesX[k] = 0;
                    } else {
                        xUbRc[k] = std::min(xUbRc[k], ub);
                    }
                }
            }
            for (size_t c = 0; c < numConeRes; ++c) {
                if (hasExternalVar[c] && uScaledSol[c] <= kScaledZeroEps && rc.u[c] > rcTol) {
                    if (exactZeroFace) {
                        uUbRc[c] = 0.0;
                    } else {
                        uUbRc[c] = std::min(uUbRc[c], (budgetDelta * 1.02) / rc.u[c]);
                    }
                }
                if (sUbRc[c] > 0.0 && sScaledSol[c] <= kScaledZeroEps &&
                    coProductFloorScaled[c] <= 0.0 && rc.s[c] > rcTol) {
                    if (exactZeroFace) {
                        sUbRc[c] = 0.0;
                    } else {
                        sUbRc[c] = std::min(sUbRc[c], (budgetDelta * 1.02) / rc.s[c]);
                    }
                }
            }
        };

        const bool useRelaxedBudget = !isDiscretePrimary;
        const double evalPrimaryAtLp = relPrimaryCost.evaluate(xScaledSol, uScaledSol, sScaledSol);
        const double primaryLockVal = std::max(isStrictByproductStage1 ? stage2Obj : stage1Obj, evalPrimaryAtLp);
        const double primaryAbsTol = std::max(
            1e-9 * std::min(1.0, relPrimaryCost.maxAbsCoeff()),
            1e-6 * std::abs(primaryLockVal));
        const double primaryBudgetDelta = tau * std::max(0.0, primaryLockVal) + primaryAbsTol;
        const bool exactPrimaryFace = (tau <= 1e-9);

        if (lockOrphanZero) {
            applyRcTightening(rcOrphan, 0.0, true);
        }
        if (isStrictByproductStage1) {
            applyRcTightening(rcStage1, 0.0, true);
            if (useRelaxedBudget && stage2Optimal) {
                applyRcTightening(rcStage2, primaryBudgetDelta, exactPrimaryFace);
            }
        } else if (useRelaxedBudget) {
            applyRcTightening(rcStage1, primaryBudgetDelta, exactPrimaryFace);
        }

        // Compute LP baseline stats & tight provably-lossless Big-M bounds
        std::vector<uint8_t> lpSupportMask(numCands, 0);
        double lpActiveNodes = 0.0;
        double lpBuiltMachines = 0.0;
        double lpEffMachines = 0.0;
        double maxSingleLpBuilt = 0.0;
        for (size_t k = 0; k < numCands; ++k) {
            if (xScaledSol[k] > kScaledZeroEps) {
                survivesX[k] = 1; // Always retain warm-start support
                lpSupportMask[k] = 1;
                const double mVal = candMachFactor[k] * xScaledSol[k];
                const double nVal = std::max(1.0, std::ceil(std::max(0.0, mVal - 1e-5)));
                lpActiveNodes += 1.0;
                lpBuiltMachines += nVal;
                lpEffMachines += mVal;
                maxSingleLpBuilt = std::max(maxSingleLpBuilt, nVal);
            }
        }
        const double avgMachPerNode = std::max(1.0, lpEffMachines / std::max(1.0, lpActiveNodes));

        size_t preSurvivingCount = 0;
        for (size_t k = 0; k < numCands; ++k) {
            if (survivesX[k]) ++preSurvivingCount;
        }

        const bool softByproductPenalty =
            (req.byproduct_policy == GeneratorByproductPolicy::AllowWithPenalty) &&
            (req.objective != GeneratorObjectiveKind::MinimizeByproducts) &&
            !customIncludesByproducts &&
            (isDiscretePrimary || !exactPrimaryFace);

        double totalScaledDemand = 1.0;
        double totalNormDemand = 0.0;
        for (size_t c = 0; c < numConeRes; ++c) {
            totalScaledDemand += demandByCone[c] / resScale[c];
            if (demandByCone[c] > 0.0) {
                totalNormDemand += demandByCone[c] * resourceNormWeight(coneResources[c]);
            }
            if (c < coProductFloorScaled.size() && coProductFloorScaled[c] > 0.0) {
                totalScaledDemand += coProductFloorScaled[c];
                totalNormDemand +=
                    (coProductFloorScaled[c] * resScale[c]) * resourceNormWeight(coneResources[c]);
            }
        }
        const double bypScaleDenom = std::max(1e-6, totalNormDemand);
        const double lpBypCost = costByp.evaluate(xScaledSol, uScaledSol, sScaledSol);

        const double wBypMilp = [&]() -> double {
            if (!softByproductPenalty) return 0.0;
            if (req.objective == GeneratorObjectiveKind::MinimizeNodes) return 1e-4 / bypScaleDenom;
            if (req.objective == GeneratorObjectiveKind::MinimizeMachines) return 0.15 / bypScaleDenom;
            return std::min(3.5 / bypScaleDenom, 12.0 / std::max(bypScaleDenom, lpBypCost));
        }();
        const double minSafeN = std::max(10.0, maxSingleLpBuilt + 10.0);
        double globalNMax = minSafeN;
        if (req.objective == GeneratorObjectiveKind::MinimizeNodes) {
            globalNMax = std::ceil(std::max({250.0, minSafeN, 10.0 * std::max(lpBuiltMachines, 20.0)}));
        } else if (req.objective == GeneratorObjectiveKind::MinimizeMachines) {
            const double lpScore = lpBuiltMachines + 0.25 * lpActiveNodes + wBypMilp * lpBypCost;
            globalNMax = std::ceil(std::max(minSafeN, 2.0 * lpScore + 10.0));
        } else {
            const double lpScore = (lpEffMachines / avgMachPerNode) + lambda * lpActiveNodes + wBypMilp * lpBypCost;
            globalNMax = std::ceil(std::max(minSafeN, 1.5 * lpScore * avgMachPerNode + 10.0));
        }
        globalNMax = std::min(globalNMax, 1e8);

        // Compute a safe column-scaled flow ceiling so high-parallel recipes (tiny machFactor)
        // never inflate xUbK to 1e11 and inject 1e-12 coefficients into SCIP linking rows.
        double maxLpXScaled = 1.0;
        for (size_t k = 0; k < numCands; ++k) {
            maxLpXScaled = std::max(maxLpXScaled, xScaledSol[k]);
        }
        const double maxReasonableXScaled = std::max({1000.0, 200.0 * totalScaledDemand, 50.0 * maxLpXScaled});

        // Stage-lock tolerances (shared across MILP stages and Post-MILP Polish)
        const double bypFloorScale = std::min(1.0, costByp.maxAbsCoeff());
        const double strictBypTol = std::max(1e-9 * bypFloorScale, 1e-6 * std::abs(stage1Obj));
        const bool lockStage2ByproductsAtZeroTau =
            useRelaxedBudget && exactPrimaryFace && stage2Optimal &&
            !isStrictByproductStage1 &&
            req.byproduct_policy == GeneratorByproductPolicy::AllowWithPenalty &&
            req.objective != GeneratorObjectiveKind::MinimizeByproducts &&
            !customIncludesByproducts;
        const double stage2BypTol = std::max(1e-9 * bypFloorScale, 1e-6 * std::abs(unguardedStage2BypVal));
        const double lpPowerVal = costPower.empty()
            ? 0.0
            : costPower.evaluate(xScaledSol, uScaledSol, sScaledSol);
        bool relaxedPrimaryAllNonNeg = true;
        for (double v : relPrimaryCost.x) {
            if (std::isfinite(v) && v < 0.0) { relaxedPrimaryAllNonNeg = false; break; }
        }
        if (relaxedPrimaryAllNonNeg) {
            for (double v : relPrimaryCost.u) {
                if (std::isfinite(v) && v < 0.0) { relaxedPrimaryAllNonNeg = false; break; }
            }
        }
        if (relaxedPrimaryAllNonNeg) {
            for (double v : relPrimaryCost.s) {
                if (std::isfinite(v) && v < 0.0) { relaxedPrimaryAllNonNeg = false; break; }
            }
        }

        const double machRefShared = std::max(1.0, lpBuiltMachines);
        const double invAvgMachShared = 1.0 / avgMachPerNode;
        const double primaryScaleShared = std::max(1.0, std::abs(primaryLockVal));
        const double wPowerMilpShared =
            (req.objective == GeneratorObjectiveKind::Balanced &&
             !costPower.empty() && balancedPStar > 1e-12)
                ? (std::max({1.0, lpEffMachines / avgMachPerNode, std::min(6.0, 0.25 * lambda * lpActiveNodes)}) /
                   balancedPStar)
                : 0.0;
        const double wRawPwrMilpShared =
            (req.objective == GeneratorObjectiveKind::MinimizeRawInputs && !costPower.empty())
                ? (0.10 * std::max(1.0, lpEffMachines / avgMachPerNode) / std::max(1.0, lpPowerVal))
                : 0.0;
        const double maxMilpPowerTermShared = 1e6 * std::max(1.0, lpBuiltMachines);

        auto evalDiscreteMilpScore = [&](const std::vector<double>& xs,
                                         const std::vector<double>& us,
                                         const std::vector<double>& ss,
                                         bool useIntBuilt,
                                         double& outBuilt,
                                         size_t& outNodes) -> double {
            outBuilt = 0.0;
            outNodes = 0;
            double effMach = 0.0;
            double prefWeighted = 0.0;
            double nonDispScore = 0.0;
            double pwrTerm = 0.0;
            for (size_t k = 0; k < numCands; ++k) {
                if (xs[k] <= kScaledZeroEps) continue;
                const double mVal = candMachFactor[k] * xs[k];
                ++outNodes;
                outBuilt += std::max(1.0, std::ceil(std::max(0.0, mVal - 1e-5)));
                effMach += mVal;
                prefWeighted += candPrefPenalty[k];
                const double yW = candidates[k].is_disposal
                    ? 0.55
                    : (lambda * candidates[k].complexity_weight);
                const double mW = candidates[k].is_disposal ? (0.1 * invAvgMachShared) : invAvgMachShared;
                nonDispScore += (yW + 1e-3 * candPrefPenalty[k]) + mVal * mW;
                if (wPowerMilpShared > 0.0 && costPower.x[k] > 0.0 && std::isfinite(costPower.x[k])) {
                    pwrTerm += std::min(costPower.x[k] * wPowerMilpShared * xs[k], maxMilpPowerTermShared);
                } else if (wRawPwrMilpShared > 0.0 && !candidates[k].is_disposal &&
                           costPower.x[k] > 0.0 && std::isfinite(costPower.x[k])) {
                    pwrTerm += std::min(costPower.x[k] * wRawPwrMilpShared * xs[k], maxMilpPowerTermShared);
                }
            }
            const double bypVal = costByp.evaluate(xs, us, ss);
            if (req.objective == GeneratorObjectiveKind::MinimizeNodes) {
                const double wM = std::clamp(0.05 / machRefShared, 1e-5, 0.01);
                return static_cast<double>(outNodes) + wM * effMach +
                       1e-4 * prefWeighted + wBypMilp * bypVal;
            }
            if (req.objective == GeneratorObjectiveKind::MinimizeMachines) {
                if (useIntBuilt) {
                    const double wM = std::clamp(0.02 / machRefShared, 1e-5, 0.005);
                    return outBuilt + 0.25 * static_cast<double>(outNodes) +
                           wM * effMach + 1e-4 * prefWeighted + wBypMilp * bypVal;
                }
                return effMach + 1.10 * static_cast<double>(outNodes) +
                       1e-4 * prefWeighted + wBypMilp * bypVal;
            }
            const double primVal = relPrimaryCost.evaluate(xs, us, ss);
            return nonDispScore + pwrTerm + (1e-3 / primaryScaleShared) * primVal + wBypMilp * bypVal;
        };

        // Single-GLOP-instance greedy subtree-aware support pruner (used both pre-SCIP to
        // tighten the warm-start hint/cutoff and post-MILP to collapse redundant parallel nodes
        // and exclusive multi-node upstream side-chains without rebuilding solvers per trial).
        auto runFastSupportPruner = [&](std::vector<uint8_t>& activeSupport,
                                        std::vector<double>& builtCap,
                                        std::vector<double>& curX,
                                        std::vector<double>& curU,
                                        std::vector<double>& curS,
                                        bool useIntBuilt,
                                        size_t maxTrials,
                                        double timeBudgetMs,
                                        double maxAllowedRelRes) -> bool {
            const absl::Time tPruneStart = absl::Now();
            std::vector<size_t> activeKs;
            std::vector<uint8_t> usedRes(numConeRes, 0);
            std::vector<uint32_t> activeOutProdCount(numConeRes, 0);
            std::vector<uint32_t> activeInConsCount(numConeRes, 0);
            std::vector<std::vector<size_t>> activeProducersOf(numConeRes);

            for (size_t k = 0; k < numCands; ++k) {
                if (!activeSupport[k]) continue;
                activeKs.push_back(k);
                for (const auto& [resIdx, amt] : candidates[k].in_amounts) {
                    if (amt > kZeroEps) {
                        const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                        usedRes[c] = 1;
                        ++activeInConsCount[c];
                    }
                }
                for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
                    if (amt > kZeroEps) {
                        const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                        usedRes[c] = 1;
                        if (!candidates[k].is_disposal) {
                            ++activeOutProdCount[c];
                            activeProducersOf[c].push_back(k);
                        }
                    }
                }
            }
            if (activeKs.empty()) return false;
            for (size_t c = 0; c < numConeRes; ++c) {
                if (demandByCone[c] > 0.0 ||
                    (c < coProductFloorScaled.size() && coProductFloorScaled[c] > 0.0) ||
                    curU[c] > kScaledZeroEps || curS[c] > kScaledZeroEps) {
                    usedRes[c] = 1;
                }
            }

            std::vector<size_t> usedResList;
            usedResList.reserve(numConeRes);
            for (size_t c = 0; c < numConeRes; ++c) {
                if (usedRes[c]) usedResList.push_back(c);
            }

            auto trial = createGlopSolver("ProductionGeneratorSupportPrune");
            if (!trial) return false;
            std::vector<MPVariable*> tx(numCands, nullptr);
            for (size_t k : activeKs) {
                tx[k] = trial->MakeNumVar(0.0, kInf, "tx_" + std::to_string(k));
            }
            std::vector<MPVariable*> tu(numConeRes, nullptr);
            std::vector<MPVariable*> ts(numConeRes, nullptr);
            for (size_t c : usedResList) {
                const uint32_t resIdx = coneResources[c];
                if (hasExternalVar[c]) {
                    const double ub =
                        (orphanGuardActive && c < orphanZeroLocked.size() && orphanZeroLocked[c])
                            ? 0.0
                            : (inputUnlimited[resIdx] ? kInf : (inputCap[resIdx] / resScale[c]));
                    tu[c] = trial->MakeNumVar(0.0, ub, "tu_" + std::to_string(c));
                }
                const auto [tsLb, tsUb] = sBoundsForSlot(c, /*enforceCoProdFloor=*/true);
                ts[c] = trial->MakeNumVar(tsLb, tsUb, "ts_" + std::to_string(c));
            }
            std::vector<double> pruneRowScale(numConeRes, 1.0);
            for (size_t c : usedResList) {
                double rowMax = std::max({
                    std::abs(demandByCone[c] / resScale[c]),
                    std::abs(curU[c]),
                    std::abs(curS[c])
                });
                for (const auto& [k, coeff] : rowNetTerms[c]) {
                    if (tx[k] != nullptr && std::isfinite(coeff)) {
                        rowMax = std::max(rowMax, std::abs(coeff * curX[k]));
                    }
                }
                if (rowMax > 1e-18 && std::isfinite(rowMax)) {
                    pruneRowScale[c] = std::clamp(rowMax, 1e-12, 1e12);
                }
            }
            for (size_t c : usedResList) {
                const double invRowSc = 1.0 / pruneRowScale[c];
                const double rhs = (demandByCone[c] / resScale[c]) * invRowSc;
                MPConstraint* row = trial->MakeRowConstraint(rhs, rhs);
                if (tu[c] != nullptr) row->SetCoefficient(tu[c], invRowSc);
                for (const auto& [k, coeff] : rowNetTerms[c]) {
                    if (tx[k] != nullptr) row->SetCoefficient(tx[k], coeff * invRowSc);
                }
                row->SetCoefficient(ts[c], -invRowSc);
            }
            auto maxPhysicalRelResidual = [&](const std::vector<double>& xs,
                                              const std::vector<double>& us,
                                              const std::vector<double>& ss) -> double {
                double maxRel = 0.0;
                for (size_t c : usedResList) {
                    const double rs = resScale[c];
                    double net = (us[c] - ss[c]) * rs - demandByCone[c];
                    double gross = std::abs(demandByCone[c]) + (us[c] + ss[c]) * rs;
                    for (const auto& [k, coeff] : rowNetTerms[c]) {
                        if (tx[k] != nullptr) {
                            const double term = coeff * xs[k] * rs;
                            net += term;
                            gross += std::abs(term);
                        }
                    }
                    if (gross > kZeroEps) {
                        const double rel = std::abs(net) / gross;
                        if (std::isfinite(rel)) maxRel = std::max(maxRel, rel);
                    }
                }
                return maxRel;
            };
            const double initPhysRel = maxPhysicalRelResidual(curX, curU, curS);
            const double maxAllowedPhysRel = std::max(1e-5, initPhysRel * 5.0);
            for (size_t c : usedResList) {
                if (extractorsByCone[c].empty()) continue;
                const uint32_t resIdx = coneResources[c];
                if (inputUnlimited[resIdx]) continue;
                bool anyExt = false;
                double maxCoeff = 1.0;
                for (size_t k : extractorsByCone[c]) {
                    if (tx[k] == nullptr) continue;
                    anyExt = true;
                    auto it = candidates[k].out_amounts.find(resIdx);
                    if (it != candidates[k].out_amounts.end()) {
                        maxCoeff = std::max(maxCoeff, (it->second * candScale[k]) / resScale[c]);
                    }
                }
                if (!anyExt && tu[c] == nullptr) continue;
                const double invScale = 1.0 / maxCoeff;
                const double rhs = (inputCap[resIdx] / resScale[c]) * invScale;
                MPConstraint* capRow = trial->MakeRowConstraint(-kInf, rhs);
                if (tu[c] != nullptr) capRow->SetCoefficient(tu[c], invScale);
                for (size_t k : extractorsByCone[c]) {
                    if (tx[k] == nullptr) continue;
                    auto it = candidates[k].out_amounts.find(resIdx);
                    if (it != candidates[k].out_amounts.end() && it->second > kZeroEps) {
                        capRow->SetCoefficient(tx[k], ((it->second * candScale[k]) / resScale[c]) * invScale);
                    }
                }
            }
            if (isStrictByproductStage1) {
                addLinearUpperBoundRow(*trial, costByp, tx, tu, ts, stage1Obj + strictBypTol);
            }
            if (useRelaxedBudget) {
                addLinearUpperBoundRow(*trial, relPrimaryCost, tx, tu, ts, primaryLockVal + primaryBudgetDelta);
            }
            if (lockStage2ByproductsAtZeroTau) {
                addLinearUpperBoundRow(*trial, costByp, tx, tu, ts, unguardedStage2BypVal + stage2BypTol);
            }

            // Set objective ONCE before the greedy loop so GLOP dual simplex stays warm across SetUB(0.0).
            LinearCost trialCost = useRelaxedBudget ? relPrimaryCost : costMach;
            if (req.byproduct_policy == GeneratorByproductPolicy::AllowWithPenalty &&
                req.objective != GeneratorObjectiveKind::MinimizeByproducts &&
                !customIncludesByproducts) {
                trialCost.addScaled(costByp, 1e-3);
            }
            const LpTerms tTerms = bindLinearCost(trialCost, tx, tu, ts);
            if (tTerms.empty()) return false;
            auto* tObj = trial->MutableObjective();
            tObj->SetOptimizationDirection(false);
            for (const auto& [var, coeff] : tTerms) {
                if (var != nullptr && std::isfinite(coeff) && coeff != 0.0) {
                    tObj->SetCoefficient(var, coeff);
                }
            }

            auto isOutputUnneeded = [&](size_t c, uint32_t decConsC) -> bool {
                return demandByCone[c] <= 0.0 &&
                       !(c < coProductFloorScaled.size() && coProductFloorScaled[c] > 0.0) &&
                       activeInConsCount[c] <= decConsC;
            };
            auto isExtAvailForCone = [&](size_t c) -> bool {
                return hasExternalVar[c] &&
                       !(orphanGuardActive && c < orphanZeroLocked.size() && orphanZeroLocked[c]);
            };
            auto isSeedCandidate = [&](size_t k) -> bool {
                if (!activeSupport[k] || candidates[k].is_disposal) return false;
                if (candidates[k].out_amounts.empty()) return false;
                bool sharesAnyOutput = false;
                bool allOutputsUnneeded = true;
                for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
                    if (amt <= kZeroEps) continue;
                    const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                    const bool unneeded = isOutputUnneeded(c, 0);
                    if (!unneeded) allOutputsUnneeded = false;
                    if (activeOutProdCount[c] >= 2 || isExtAvailForCone(c)) {
                        sharesAnyOutput = true;
                    }
                }
                return sharesAnyOutput || allOutputsUnneeded;
            };

            auto collectExclusiveDropSubtree = [&](size_t seedK) -> std::vector<size_t> {
                std::vector<size_t> dropList;
                std::unordered_set<size_t> dropSet;
                std::unordered_map<size_t, uint32_t> decCons;
                std::queue<size_t> q;
                dropSet.insert(seedK);
                dropList.push_back(seedK);
                q.push(seedK);
                while (!q.empty()) {
                    const size_t v = q.front();
                    q.pop();
                    for (const auto& [resIdx, amt] : candidates[v].in_amounts) {
                        if (amt <= kZeroEps) continue;
                        const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                        const uint32_t dc = ++decCons[c];
                        if (!isOutputUnneeded(c, dc)) continue;
                        for (size_t u : activeProducersOf[c]) {
                            if (!activeSupport[u] || dropSet.count(u) > 0) continue;
                            bool allOutsExclusive = true;
                            for (const auto& [oResIdx, oAmt] : candidates[u].out_amounts) {
                                if (oAmt <= kZeroEps) continue;
                                const size_t oc = static_cast<size_t>(resToConeSlot[oResIdx]);
                                auto dit = decCons.find(oc);
                                const uint32_t doc = (dit != decCons.end()) ? dit->second : 0u;
                                if (!isOutputUnneeded(oc, doc)) {
                                    allOutsExclusive = false;
                                    break;
                                }
                            }
                            if (allOutsExclusive && dropSet.insert(u).second) {
                                dropList.push_back(u);
                                q.push(u);
                            }
                        }
                    }
                }
                return dropList;
            };

            double curBuilt = 0.0;
            size_t curNodes = 0;
            double curScore = evalDiscreteMilpScore(curX, curU, curS, useIntBuilt, curBuilt, curNodes);
            const bool isDiscreteMin =
                (req.objective == GeneratorObjectiveKind::MinimizeMachines ||
                 req.objective == GeneratorObjectiveKind::MinimizeNodes);

            std::vector<double> trialX(numCands, 0.0);
            std::vector<double> trialU(numConeRes, 0.0);
            std::vector<double> trialS(numConeRes, 0.0);
            bool anyChanged = false;
            size_t trialsUsed = 0;

            for (int pass = 0; pass < 3; ++pass) {
                std::vector<size_t> seeds;
                for (size_t k : activeKs) {
                    if (isSeedCandidate(k)) seeds.push_back(k);
                }
                if (seeds.empty()) break;

                std::sort(seeds.begin(), seeds.end(), [&](size_t a, size_t b) {
                    const double ma = candMachFactor[a] * curX[a];
                    const double mb = candMachFactor[b] * curX[b];
                    if (isDiscreteMin) {
                        if (std::abs(ma - mb) > 1e-9) return ma < mb;
                        if (std::abs(candidates[a].complexity_weight - candidates[b].complexity_weight) > 1e-9) {
                            return candidates[a].complexity_weight > candidates[b].complexity_weight;
                        }
                    } else {
                        const double sa = (lambda * candidates[a].complexity_weight) / std::max(1e-6, ma);
                        const double sb = (lambda * candidates[b].complexity_weight) / std::max(1e-6, mb);
                        if (std::abs(sa - sb) > 1e-6 * std::max(1.0, std::max(sa, sb))) return sa > sb;
                    }
                    return a < b;
                });

                bool changedThisPass = false;
                for (size_t seedK : seeds) {
                    if (trialsUsed >= maxTrials || isCancelled(cancelFlag)) break;
                    if (absl::ToDoubleMilliseconds(absl::Now() - tPruneStart) > timeBudgetMs) break;
                    if (!isSeedCandidate(seedK)) continue;

                    const std::vector<size_t> dropList = collectExclusiveDropSubtree(seedK);
                    bool allActive = !dropList.empty();
                    for (size_t u : dropList) {
                        if (!activeSupport[u] || tx[u] == nullptr) {
                            allActive = false;
                            break;
                        }
                    }
                    if (!allActive) continue;
                    ++trialsUsed;

                    for (size_t u : dropList) {
                        tx[u]->SetUB(0.0);
                    }
                    trial->SetTimeLimit(absl::Milliseconds(100));
                    MPSolver::ResultStatus st = trial->Solve();
                    if (st == MPSolver::ABNORMAL || st == MPSolver::NOT_SOLVED) {
                        trial->Reset();
                        st = trial->Solve();
                    }

                    bool accepted = false;
                    if (st == MPSolver::OPTIMAL) {
                        for (size_t k : activeKs) {
                            trialX[k] = activeSupport[k] ? cleanScaledVal(tx[k]) : 0.0;
                        }
                        for (size_t u : dropList) {
                            trialX[u] = 0.0;
                        }
                        for (size_t c : usedResList) {
                            trialU[c] = cleanScaledVal(tu[c]);
                            trialS[c] = cleanScaledVal(ts[c]);
                        }
                        bool budgetOk = true;
                        if (useRelaxedBudget) {
                            const double primVal = relPrimaryCost.evaluate(trialX, trialU, trialS);
                            const double lim = (primaryLockVal + primaryBudgetDelta) * (1.0 + 1e-6) + 1e-7;
                            if (!std::isfinite(primVal) || primVal > lim) budgetOk = false;
                        }
                        if (budgetOk && isStrictByproductStage1) {
                            const double bypVal = costByp.evaluate(trialX, trialU, trialS);
                            const double lim = (stage1Obj + strictBypTol) * (1.0 + 1e-6) + 1e-7;
                            if (!std::isfinite(bypVal) || bypVal > lim) budgetOk = false;
                        }
                        if (budgetOk && lockStage2ByproductsAtZeroTau) {
                            const double bypVal = costByp.evaluate(trialX, trialU, trialS);
                            const double lim = (unguardedStage2BypVal + stage2BypTol) * (1.0 + 1e-6) + 1e-7;
                            if (!std::isfinite(bypVal) || bypVal > lim) budgetOk = false;
                        }
                        if (budgetOk &&
                            (maxMassBalanceRelResidual(trialX, trialU, trialS) > maxAllowedRelRes ||
                             maxPhysicalRelResidual(trialX, trialU, trialS) > maxAllowedPhysRel)) {
                            budgetOk = false;
                        }
                        if (budgetOk) {
                            double trialBuilt = 0.0;
                            size_t trialNodes = 0;
                            const double trialScore = evalDiscreteMilpScore(
                                trialX, trialU, trialS, useIntBuilt, trialBuilt, trialNodes);
                            const bool builtOk =
                                (req.objective != GeneratorObjectiveKind::MinimizeMachines) ||
                                (trialBuilt <= curBuilt + 1e-6);
                            if (trialNodes < curNodes && builtOk && trialScore < curScore - 1e-6) {
                                accepted = true;
                                for (size_t k : activeKs) {
                                    if (!activeSupport[k]) continue;
                                    const double mVal = candMachFactor[k] * trialX[k];
                                    const bool nowActive = (trialX[k] > kScaledZeroEps);
                                    if (!nowActive) {
                                        activeSupport[k] = 0;
                                        builtCap[k] = 0.0;
                                        tx[k]->SetUB(0.0);
                                        for (const auto& [resIdx, amt] : candidates[k].in_amounts) {
                                            if (amt > kZeroEps) {
                                                const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                                                if (activeInConsCount[c] > 0) --activeInConsCount[c];
                                            }
                                        }
                                        if (!candidates[k].is_disposal) {
                                            for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
                                                if (amt > kZeroEps) {
                                                    const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                                                    if (activeOutProdCount[c] > 0) --activeOutProdCount[c];
                                                }
                                            }
                                        }
                                    } else if (std::isfinite(builtCap[k])) {
                                        builtCap[k] = std::max(1.0, std::ceil(std::max(0.0, mVal - 1e-5)));
                                    }
                                    curX[k] = nowActive ? trialX[k] : 0.0;
                                }
                                for (size_t c : usedResList) {
                                    curU[c] = trialU[c];
                                    curS[c] = trialS[c];
                                }
                                curBuilt = trialBuilt;
                                curNodes = trialNodes;
                                curScore = trialScore;
                                changedThisPass = true;
                                anyChanged = true;
                            }
                        }
                    }
                    if (!accepted) {
                        for (size_t u : dropList) {
                            if (activeSupport[u]) {
                                tx[u]->SetUB(kInf);
                            }
                        }
                    }
                }
                if (!changedThisPass || trialsUsed >= maxTrials ||
                    absl::ToDoubleMilliseconds(absl::Now() - tPruneStart) > timeBudgetMs) {
                    break;
                }
            }
            return anyChanged;
        };

        auto solveMilpSubset = [&](const std::vector<uint8_t>& subsetMask,
                                   const std::vector<double>& hintX,
                                   const std::vector<double>& hintU,
                                   const std::vector<double>& hintS,
                                   int timeLimitMs,
                                   MilpModelSize modelSize,
                                   double relativeMipGap,
                                   bool useRcBounds = true,
                                   double feasTol = 1e-8,
                                   bool safeNumerics = false,
                                   int maxNodes = -1,
                                   int stallNodes = -1) -> MilpSolveOutcome {
            MilpSolveOutcome out;
            MilpSolverChoice milpChoice =
                createMilpSolver("ProductionGeneratorMILP", timeLimitMs, modelSize,
                                 feasTol, safeNumerics, maxNodes, stallNodes);
            out.backend_name = milpChoice.backend_name;
            if (!milpChoice.solver) {
                return out;
            }
            out.backend_available = true;
            MPSolver& milp = *milpChoice.solver;

            size_t subsetCount = 0;
            for (size_t k = 0; k < numCands; ++k) {
                if (subsetMask[k]) ++subsetCount;
            }
            out.binary_count = subsetCount;

            const bool useIntegerBuiltVars =
                (req.objective == GeneratorObjectiveKind::MinimizeMachines) && (subsetCount <= 128);

            // Only materialize cone resource variables and balance rows touched by this subset or targets
            std::vector<uint8_t> usedConeRes(numConeRes, 0);
            for (size_t c = 0; c < numConeRes; ++c) {
                if (demandByCone[c] > 0.0 ||
                    (c < coProductFloorScaled.size() && coProductFloorScaled[c] > 0.0) ||
                    hintU[c] > kScaledZeroEps || hintS[c] > kScaledZeroEps) {
                    usedConeRes[c] = 1;
                    continue;
                }
                for (const auto& [k, _] : rowNetTerms[c]) {
                    if (subsetMask[k]) {
                        usedConeRes[c] = 1;
                        break;
                    }
                }
            }

            // Incumbent-anchored local column + row equilibration strictly over subsetMask so
            // wide-ratio cones (e.g. global Ruiz lp_max_col_scale = 6.87e11) cannot leave active
            // equality coefficients below SCIP's numerics/epsilon (1e-9).
            std::vector<double> colLocalScale(numCands, 1.0);
            for (size_t k = 0; k < numCands; ++k) {
                if (subsetMask[k] && hintX[k] > 0.0 && std::isfinite(hintX[k])) {
                    colLocalScale[k] = std::clamp(hintX[k], 1e-8, 1e8);
                }
            }
            std::vector<double> rowLocalScale(numConeRes, 1.0);
            for (size_t c = 0; c < numConeRes; ++c) {
                if (!usedConeRes[c]) continue;
                double incRowMax = std::max({
                    std::abs(demandByCone[c] / resScale[c]),
                    (c < coProductFloorScaled.size() ? coProductFloorScaled[c] : 0.0),
                    hintU[c],
                    hintS[c]
                });
                for (const auto& [k, coeff] : rowNetTerms[c]) {
                    if (subsetMask[k] && hintX[k] > 0.0 && std::isfinite(coeff)) {
                        incRowMax = std::max(incRowMax, std::abs(coeff * colLocalScale[k]));
                    }
                }
                if (incRowMax <= 1e-30) {
                    for (const auto& [k, coeff] : rowNetTerms[c]) {
                        if (subsetMask[k] && std::isfinite(coeff)) {
                            incRowMax = std::max(incRowMax, std::abs(coeff * colLocalScale[k]));
                        }
                    }
                }
                if (incRowMax > 1e-18 && std::isfinite(incRowMax)) {
                    rowLocalScale[c] = std::clamp(incRowMax, 1e-8, 1e8);
                }
            }
            std::vector<double> nonIncColMax(numCands, 0.0);
            for (size_t c = 0; c < numConeRes; ++c) {
                if (!usedConeRes[c]) continue;
                const double invRow = 1.0 / rowLocalScale[c];
                for (const auto& [k, coeff] : rowNetTerms[c]) {
                    if (subsetMask[k] && hintX[k] <= 0.0 && std::isfinite(coeff)) {
                        nonIncColMax[k] = std::max(nonIncColMax[k], std::abs(coeff * invRow));
                    }
                }
            }
            for (size_t k = 0; k < numCands; ++k) {
                if (subsetMask[k] && hintX[k] <= 0.0 &&
                    nonIncColMax[k] > 1e-18 && std::isfinite(nonIncColMax[k])) {
                    colLocalScale[k] = std::clamp(1.0 / nonIncColMax[k], 1e-8, 1e8);
                }
            }

            std::vector<MPVariable*> mx(numCands, nullptr);
            std::vector<MPVariable*> my(numCands, nullptr);
            std::vector<MPVariable*> mn(numCands, nullptr);
            std::vector<double> xUbMilp(numCands, 0.0);
            std::vector<double> xUbLocal(numCands, 0.0);
            std::vector<double> nMaxMilp(numCands, 0.0);
            std::vector<double> yHintLocal(numCands, 0.0);
            std::vector<double> nHintLocal(numCands, 0.0);

            const double extraRelax = useRcBounds ? 0.0 : (1e-4 * std::max(1.0, std::abs(primaryLockVal)));
            const double primaryBudgetUb = primaryLockVal + primaryBudgetDelta + extraRelax;

            for (size_t k = 0; k < numCands; ++k) {
                if (!subsetMask[k]) continue;
                const double hx = hintX[k];
                const double mf = std::max(1e-12, candMachFactor[k]);
                if (hx > kScaledZeroEps) {
                    yHintLocal[k] = 1.0;
                    nHintLocal[k] = std::max(1.0, std::ceil(std::max(0.0, mf * hx - 1e-5)));
                }
                double nMaxK = globalNMax;
                if (useRcBounds && std::isfinite(xUbRc[k])) {
                    const double nFromRc = std::ceil(mf * xUbRc[k] + 1.0);
                    nMaxK = std::min(nMaxK, std::max(1.0, nFromRc));
                }
                nMaxK = std::max(nMaxK, std::max(1.0, nHintLocal[k]));

                double xUbK = std::min(nMaxK / mf, maxReasonableXScaled);
                if (useRcBounds && std::isfinite(xUbRc[k])) {
                    xUbK = std::min(xUbK, xUbRc[k]);
                }
                if (useRelaxedBudget && relaxedPrimaryAllNonNeg && primaryBudgetUb > 0.0 &&
                    k < relPrimaryCost.x.size() &&
                    relPrimaryCost.x[k] > 0.0 && std::isfinite(relPrimaryCost.x[k])) {
                    xUbK = std::min(xUbK, (primaryBudgetUb * 1.02) / relPrimaryCost.x[k]);
                }
                xUbK = std::max(xUbK, std::max(1e-9, hx * 1.001));
                nMaxK = std::max(nMaxK, std::ceil(mf * xUbK + 1.0));
                xUbMilp[k] = xUbK;
                double xUbLoc = xUbK / colLocalScale[k];
                // Prevent extreme finite upper bounds (> 1e10) from driving actRow coefficients
                // below SCIP's numerics/epsilon (1e-9) and triggering SoPlex LP errors.
                const double hintLocal = std::isfinite(hx) ? (hx / colLocalScale[k]) : 0.0;
                if (xUbLoc > 1e10 && hintLocal * 10.0 <= 1e10) {
                    xUbLoc = 1e10;
                }
                xUbLocal[k] = xUbLoc;
                nMaxMilp[k] = nMaxK;

                const std::string ks = std::to_string(k);
                mx[k] = milp.MakeNumVar(0.0, xUbLocal[k], "mx_" + ks);
                my[k] = milp.MakeBoolVar("my_" + ks);
                if (useIntegerBuiltVars) {
                    mn[k] = milp.MakeIntVar(0.0, nMaxK, "mn_" + ks);
                }
            }

            std::vector<MPVariable*> mu(numConeRes, nullptr);
            std::vector<MPVariable*> ms(numConeRes, nullptr);
            for (size_t c = 0; c < numConeRes; ++c) {
                if (!usedConeRes[c]) continue;
                const uint32_t resIdx = coneResources[c];
                const double rSc = rowLocalScale[c];
                if (hasExternalVar[c]) {
                    const double baseU =
                        (orphanGuardActive && c < orphanZeroLocked.size() && orphanZeroLocked[c])
                            ? 0.0
                            : (inputUnlimited[resIdx] ? kInf : (inputCap[resIdx] / resScale[c]));
                    const double ub = useRcBounds
                        ? ((uUbRc[c] <= 0.0 && hintU[c] <= kScaledZeroEps)
                               ? 0.0
                               : std::max(hintU[c] * 1.001, uUbRc[c]))
                        : baseU;
                    if (ub > 0.0) {
                        const double rawScaledUb = std::isfinite(ub) ? (ub / rSc) : kInf;
                        const double scaledUb = (rawScaledUb > 1e10) ? kInf : rawScaledUb;
                        mu[c] = milp.MakeNumVar(0.0, scaledUb, "mu_" + std::to_string(c));
                    }
                }
                const auto [baseSLb, baseS] = sBoundsForSlot(c, /*enforceCoProdFloor=*/true);
                const double sub = useRcBounds
                    ? ((sUbRc[c] <= 0.0 && hintS[c] <= kScaledZeroEps && baseSLb <= 0.0)
                           ? 0.0
                           : std::max({hintS[c] * 1.001, baseSLb, sUbRc[c]}))
                    : baseS;
                const double scaledSLb = baseSLb / rSc;
                const double rawScaledSub = std::isfinite(sub) ? std::max(scaledSLb, sub / rSc) : kInf;
                const double scaledSub = (rawScaledSub > 1e10 && rawScaledSub > scaledSLb * 10.0)
                    ? kInf
                    : rawScaledSub;
                ms[c] = milp.MakeNumVar(scaledSLb, scaledSub, "ms_" + std::to_string(c));
            }

            // Mass-balance equalities (incumbent-anchored local column + row equilibration)
            for (size_t c = 0; c < numConeRes; ++c) {
                if (!usedConeRes[c]) continue;
                const double invRow = 1.0 / rowLocalScale[c];
                const double rhs = (demandByCone[c] / resScale[c]) * invRow;
                MPConstraint* row = milp.MakeRowConstraint(rhs, rhs);
                if (mu[c] != nullptr) row->SetCoefficient(mu[c], 1.0);
                for (const auto& [k, coeff] : rowNetTerms[c]) {
                    if (mx[k] != nullptr) {
                        const double sc = coeff * (colLocalScale[k] * invRow);
                        if (std::abs(sc) >= 1e-11) {
                            row->SetCoefficient(mx[k], sc);
                        }
                    }
                }
                if (ms[c] != nullptr) row->SetCoefficient(ms[c], -1.0);
            }

            // Extractor cap coupling
            for (size_t c = 0; c < numConeRes; ++c) {
                if (!usedConeRes[c] || extractorsByCone[c].empty()) continue;
                const uint32_t resIdx = coneResources[c];
                if (inputUnlimited[resIdx]) continue;
                bool anyExtInSubset = false;
                double maxCoeff = std::max(1.0, rowLocalScale[c]);
                for (size_t k : extractorsByCone[c]) {
                    if (mx[k] == nullptr) continue;
                    anyExtInSubset = true;
                    auto it = candidates[k].out_amounts.find(resIdx);
                    if (it != candidates[k].out_amounts.end()) {
                        maxCoeff = std::max(
                            maxCoeff, ((it->second * candScale[k]) / resScale[c]) * colLocalScale[k]);
                    }
                }
                if (!anyExtInSubset && mu[c] == nullptr) continue;
                const double invScale = 1.0 / maxCoeff;
                const double rhs = (inputCap[resIdx] / resScale[c]) * invScale;
                MPConstraint* capRow = milp.MakeRowConstraint(-kInf, rhs);
                if (mu[c] != nullptr) capRow->SetCoefficient(mu[c], invScale * rowLocalScale[c]);
                for (size_t k : extractorsByCone[c]) {
                    if (mx[k] == nullptr) continue;
                    auto it = candidates[k].out_amounts.find(resIdx);
                    if (it != candidates[k].out_amounts.end() && it->second > kZeroEps) {
                        capRow->SetCoefficient(
                            mx[k], (((it->second * candScale[k]) / resScale[c]) * colLocalScale[k]) * invScale);
                    }
                }
            }

            // Candidate discrete linking constraints are created AFTER OBBT tightening below
            // so SCIP's Big-M rows mx[k] / xUbLocal[k] <= my[k] use the tightest lossless bounds.

            // Per-recipe variant/tier exclusivity cuts (deterministic set-packing cliques):
            // group candidates by (recipe_idx, sorted ResourceChoice bindings) so distinct
            // machines and auto-enum tiers of the same recipe stoichiometry cannot co-activate
            // unless the LP warm-start already activates > 1 variant in that group.
            {
                using ResChoiceKey = std::vector<std::pair<std::string, std::string>>;
                std::map<std::pair<uint32_t, ResChoiceKey>, std::vector<size_t>> exclGroups;
                for (size_t k = 0; k < numCands; ++k) {
                    if (my[k] == nullptr) continue;
                    const uint32_t rIdx = candidates[k].recipe_idx;
                    const uint32_t mIdx = candidates[k].machine_idx;
                    ResChoiceKey rcKey;
                    if (index.m_recipeHasResourceParam[rIdx] ||
                        (mIdx < machineHasExtraResourceParam.size() && machineHasExtraResourceParam[mIdx])) {
                        materializeCandidateParams(*pkg, candidates[k]);
                        for (const auto& [pid, pval] : candidates[k].params) {
                            const gamedata::ParameterDef* pdef = pkg->findParameter(pid);
                            if (pdef != nullptr && pdef->type == gamedata::ParameterType::ResourceChoice) {
                                rcKey.emplace_back(pid, pval.isString() ? pval.asString() : "");
                            }
                        }
                        std::sort(rcKey.begin(), rcKey.end());
                    }
                    exclGroups[{rIdx, std::move(rcKey)}].push_back(k);
                }
                for (const auto& [_, grp] : exclGroups) {
                    if (grp.size() < 2) continue;
                    size_t activeInHint = 0;
                    for (size_t k : grp) {
                        if (yHintLocal[k] > 0.5) ++activeInHint;
                    }
                    if (activeInHint <= 1) {
                        MPConstraint* cliqueRow = milp.MakeRowConstraint(-kInf, 1.0);
                        for (size_t k : grp) {
                            cliqueRow->SetCoefficient(my[k], 1.0);
                        }
                    }
                }
            }

            // Stage-lock budget rows
            if (isStrictByproductStage1) {
                addLinearUpperBoundRow(
                    milp, costByp, mx, mu, ms, stage1Obj + strictBypTol + extraRelax,
                    &colLocalScale, &rowLocalScale, &rowLocalScale);
            }
            if (useRelaxedBudget) {
                addLinearUpperBoundRow(
                    milp, relPrimaryCost, mx, mu, ms, primaryBudgetUb,
                    &colLocalScale, &rowLocalScale, &rowLocalScale);
            }
            if (lockStage2ByproductsAtZeroTau) {
                addLinearUpperBoundRow(
                    milp, costByp, mx, mu, ms, unguardedStage2BypVal + stage2BypTol + extraRelax,
                    &colLocalScale, &rowLocalScale, &rowLocalScale);
            }

            // MILP Objective
            auto* mObj = milp.MutableObjective();
            mObj->SetOptimizationDirection(false);
            auto addLinearToObj = [&](const LinearCost& lc, double scale) {
                if (scale <= 0.0) return;
                for (size_t k = 0; k < numCands; ++k) {
                    if (mx[k] != nullptr && lc.x[k] != 0.0) {
                        mObj->SetCoefficient(
                            mx[k], mObj->GetCoefficient(mx[k]) + lc.x[k] * colLocalScale[k] * scale);
                    }
                }
                for (size_t c = 0; c < numConeRes; ++c) {
                    const double rSc = rowLocalScale[c];
                    if (mu[c] != nullptr && lc.u[c] != 0.0) {
                        mObj->SetCoefficient(mu[c], mObj->GetCoefficient(mu[c]) + lc.u[c] * rSc * scale);
                    }
                    if (ms[c] != nullptr && lc.s[c] != 0.0) {
                        mObj->SetCoefficient(ms[c], mObj->GetCoefficient(ms[c]) + lc.s[c] * rSc * scale);
                    }
                }
            };

            const double machRef = std::max(1.0, lpBuiltMachines);
            if (req.objective == GeneratorObjectiveKind::MinimizeNodes) {
                const double wM = std::clamp(0.05 / machRef, 1e-5, 0.01);
                for (size_t k = 0; k < numCands; ++k) {
                    if (mx[k] == nullptr) continue;
                    mObj->SetCoefficient(my[k], 1.0 + 1e-4 * candPrefPenalty[k]);
                    mObj->SetCoefficient(mx[k], wM * candMachFactor[k] * colLocalScale[k]);
                }
                if (wBypMilp > 0.0) {
                    addLinearToObj(costByp, wBypMilp);
                }
            } else if (req.objective == GeneratorObjectiveKind::MinimizeMachines) {
                if (useIntegerBuiltVars) {
                    const double wM = std::clamp(0.02 / machRef, 1e-5, 0.005);
                    for (size_t k = 0; k < numCands; ++k) {
                        if (mx[k] == nullptr) continue;
                        mObj->SetCoefficient(mn[k], 1.0);
                        mObj->SetCoefficient(my[k], 0.25 + 1e-4 * candPrefPenalty[k]);
                        mObj->SetCoefficient(mx[k], wM * candMachFactor[k] * colLocalScale[k]);
                    }
                } else {
                    for (size_t k = 0; k < numCands; ++k) {
                        if (mx[k] == nullptr) continue;
                        mObj->SetCoefficient(mx[k], candMachFactor[k] * colLocalScale[k]);
                        mObj->SetCoefficient(my[k], 1.10 + 1e-4 * candPrefPenalty[k]);
                    }
                }
                if (wBypMilp > 0.0) {
                    addLinearToObj(costByp, wBypMilp);
                }
            } else {
                const double invAvgMach = 1.0 / avgMachPerNode;
                for (size_t k = 0; k < numCands; ++k) {
                    if (mx[k] == nullptr) continue;
                    const double yWeight = candidates[k].is_disposal
                        ? 0.55
                        : (lambda * candidates[k].complexity_weight);
                    const double mWeight = candidates[k].is_disposal ? (0.1 * invAvgMach) : invAvgMach;
                    mObj->SetCoefficient(my[k], yWeight + 1e-3 * candPrefPenalty[k]);
                    mObj->SetCoefficient(mx[k], candMachFactor[k] * mWeight * colLocalScale[k]);
                }
                if (req.objective == GeneratorObjectiveKind::Balanced &&
                    !costPower.empty() && balancedPStar > 1e-12) {
                    // Scale power penalty to match the total machine term in MILP so MILP
                    // cannot spend its 5% primary slack on gratuitous 4x-power overclocking
                    // just to shave 1 built machine, while still compacting low-power nodes.
                    const double wPowerMilp =
                        std::max({1.0, lpEffMachines / avgMachPerNode, std::min(6.0, 0.25 * lambda * lpActiveNodes)}) /
                        balancedPStar;
                    const double maxMilpPowerTerm = 1e6 * std::max(1.0, lpBuiltMachines);
                    for (size_t k = 0; k < numCands; ++k) {
                        if (mx[k] != nullptr && costPower.x[k] > 0.0 && std::isfinite(costPower.x[k])) {
                            const double term = std::min(costPower.x[k] * wPowerMilp * colLocalScale[k], maxMilpPowerTerm);
                            mObj->SetCoefficient(mx[k], mObj->GetCoefficient(mx[k]) + term);
                        }
                    }
                } else if (req.objective == GeneratorObjectiveKind::MinimizeRawInputs && !costPower.empty()) {
                    const double wRawPwrMilp =
                        0.10 * std::max(1.0, lpEffMachines / avgMachPerNode) / std::max(1.0, lpPowerVal);
                    const double maxMilpPowerTerm = 1e6 * std::max(1.0, lpBuiltMachines);
                    for (size_t k = 0; k < numCands; ++k) {
                        if (candidates[k].is_disposal) continue;
                        if (mx[k] != nullptr && costPower.x[k] > 0.0 && std::isfinite(costPower.x[k])) {
                            const double term = std::min(costPower.x[k] * wRawPwrMilp * colLocalScale[k], maxMilpPowerTerm);
                            mObj->SetCoefficient(mx[k], mObj->GetCoefficient(mx[k]) + term);
                        }
                    }
                }
                const double primaryScale = std::max(1.0, std::abs(primaryLockVal));
                addLinearToObj(relPrimaryCost, 1e-3 / primaryScale);
                if (wBypMilp > 0.0) {
                    addLinearToObj(costByp, wBypMilp);
                }
            }

            // Cap post-scaling objective magnitudes so extreme local column scales cannot
            // produce 1e14+ objective coefficients that destabilize SCIP/SoPlex LP solves.
            {
                const double maxObjCoeff = 1e6 * std::max(1.0, lpBuiltMachines);
                for (size_t k = 0; k < numCands; ++k) {
                    if (mx[k] != nullptr) {
                        const double v = mObj->GetCoefficient(mx[k]);
                        if (std::abs(v) > maxObjCoeff) {
                            mObj->SetCoefficient(mx[k], std::copysign(maxObjCoeff, v));
                        }
                    }
                }
                for (size_t c = 0; c < numConeRes; ++c) {
                    if (mu[c] != nullptr) {
                        const double v = mObj->GetCoefficient(mu[c]);
                        if (std::abs(v) > maxObjCoeff) {
                            mObj->SetCoefficient(mu[c], std::copysign(maxObjCoeff, v));
                        }
                    }
                    if (ms[c] != nullptr) {
                        const double v = mObj->GetCoefficient(ms[c]);
                        if (std::abs(v) > maxObjCoeff) {
                            mObj->SetCoefficient(ms[c], std::copysign(maxObjCoeff, v));
                        }
                    }
                }
            }

            // Snap and verify warm-start hint in the local-equilibrated MILP coordinate frame
            // so trace-byproduct rows with small rowLocalScale never amplify GLOP's primal
            // tolerance into a rejected "Solution hint is INFEASIBLE" in SCIP.
            std::vector<double> hXLocal(numCands, 0.0);
            std::vector<double> hULocal(numConeRes, 0.0);
            std::vector<double> hSLocal(numConeRes, 0.0);
            for (size_t k = 0; k < numCands; ++k) {
                if (mx[k] != nullptr && std::isfinite(hintX[k])) {
                    hXLocal[k] = std::clamp(hintX[k] / colLocalScale[k], mx[k]->lb(), mx[k]->ub());
                }
            }
            for (size_t c = 0; c < numConeRes; ++c) {
                const double invRow = 1.0 / rowLocalScale[c];
                if (mu[c] != nullptr && std::isfinite(hintU[c])) {
                    hULocal[c] = std::clamp(hintU[c] * invRow, mu[c]->lb(), mu[c]->ub());
                }
                if (ms[c] != nullptr && std::isfinite(hintS[c])) {
                    hSLocal[c] = std::clamp(hintS[c] * invRow, ms[c]->lb(), ms[c]->ub());
                }
            }

            auto computeMaxLocalEqResidual = [&](const std::vector<double>& hxL,
                                                 const std::vector<double>& huL,
                                                 const std::vector<double>& hsL) -> double {
                double maxRes = 0.0;
                for (size_t c = 0; c < numConeRes; ++c) {
                    if (!usedConeRes[c]) continue;
                    const double invRow = 1.0 / rowLocalScale[c];
                    const double rhs = (demandByCone[c] / resScale[c]) * invRow;
                    double lhs = huL[c] - hsL[c];
                    for (const auto& [k, coeff] : rowNetTerms[c]) {
                        if (mx[k] != nullptr) {
                            lhs += (coeff * (colLocalScale[k] * invRow)) * hxL[k];
                        }
                    }
                    const double res = std::abs(lhs - rhs);
                    if (std::isfinite(res)) {
                        maxRes = std::max(maxRes, res);
                    }
                }
                return maxRes;
            };

            // Pass 1: O(nnz) exact slack snap on every free-slack mass-balance row
            for (size_t c = 0; c < numConeRes; ++c) {
                if (!usedConeRes[c] || ms[c] == nullptr || ms[c]->ub() <= ms[c]->lb()) continue;
                const double invRow = 1.0 / rowLocalScale[c];
                const double rhs = (demandByCone[c] / resScale[c]) * invRow;
                double net = hULocal[c] - rhs;
                for (const auto& [k, coeff] : rowNetTerms[c]) {
                    if (mx[k] != nullptr) {
                        net += (coeff * (colLocalScale[k] * invRow)) * hXLocal[k];
                    }
                }
                if (std::isfinite(net) && net >= ms[c]->lb() - 1e-15 && net <= ms[c]->ub() + 1e-15) {
                    hSLocal[c] = std::clamp(net, ms[c]->lb(), ms[c]->ub());
                }
            }

            double maxLocalRes = computeMaxLocalEqResidual(hXLocal, hULocal, hSLocal);

            // Pass 2: Tiny incumbent-support local-scaled GLOP snap when Pass 1 still exceeds SCIP feastol
            if (milpChoice.type != MPSolver::HIGHS_MIXED_INTEGER_PROGRAMMING &&
                maxLocalRes > feasTol * 0.25) {
                std::unique_ptr<MPSolver> snapLp = createGlopSolver("ProductionGeneratorMilpHintSnap");
                if (snapLp != nullptr) {
                    std::vector<MPVariable*> sx(numCands, nullptr);
                    std::vector<MPVariable*> su(numConeRes, nullptr);
                    std::vector<MPVariable*> ss(numConeRes, nullptr);
                    for (size_t k = 0; k < numCands; ++k) {
                        if (mx[k] != nullptr && yHintLocal[k] > 0.5) {
                            sx[k] = snapLp->MakeNumVar(0.0, xUbLocal[k], "sx_" + std::to_string(k));
                        }
                    }
                    for (size_t c = 0; c < numConeRes; ++c) {
                        if (!usedConeRes[c]) continue;
                        if (mu[c] != nullptr) {
                            su[c] = snapLp->MakeNumVar(mu[c]->lb(), mu[c]->ub(), "su_" + std::to_string(c));
                        }
                        if (ms[c] != nullptr) {
                            ss[c] = snapLp->MakeNumVar(ms[c]->lb(), ms[c]->ub(), "ss_" + std::to_string(c));
                        }
                    }
                    for (size_t c = 0; c < numConeRes; ++c) {
                        if (!usedConeRes[c]) continue;
                        const double invRow = 1.0 / rowLocalScale[c];
                        const double rhs = (demandByCone[c] / resScale[c]) * invRow;
                        MPConstraint* row = snapLp->MakeRowConstraint(rhs, rhs);
                        if (su[c] != nullptr) row->SetCoefficient(su[c], 1.0);
                        for (const auto& [k, coeff] : rowNetTerms[c]) {
                            if (sx[k] != nullptr) {
                                row->SetCoefficient(sx[k], coeff * (colLocalScale[k] * invRow));
                            }
                        }
                        if (ss[c] != nullptr) row->SetCoefficient(ss[c], -1.0);
                    }
                    for (size_t c = 0; c < numConeRes; ++c) {
                        if (!usedConeRes[c] || extractorsByCone[c].empty()) continue;
                        const uint32_t resIdx = coneResources[c];
                        if (inputUnlimited[resIdx]) continue;
                        bool anyExt = false;
                        double maxCoeff = std::max(1.0, rowLocalScale[c]);
                        for (size_t k : extractorsByCone[c]) {
                            if (sx[k] == nullptr) continue;
                            anyExt = true;
                            auto it = candidates[k].out_amounts.find(resIdx);
                            if (it != candidates[k].out_amounts.end()) {
                                maxCoeff = std::max(
                                    maxCoeff, ((it->second * candScale[k]) / resScale[c]) * colLocalScale[k]);
                            }
                        }
                        if (!anyExt && su[c] == nullptr) continue;
                        const double invScale = 1.0 / maxCoeff;
                        const double rhs = (inputCap[resIdx] / resScale[c]) * invScale;
                        MPConstraint* capRow = snapLp->MakeRowConstraint(-kInf, rhs);
                        if (su[c] != nullptr) capRow->SetCoefficient(su[c], invScale * rowLocalScale[c]);
                        for (size_t k : extractorsByCone[c]) {
                            if (sx[k] == nullptr) continue;
                            auto it = candidates[k].out_amounts.find(resIdx);
                            if (it != candidates[k].out_amounts.end() && it->second > kZeroEps) {
                                capRow->SetCoefficient(
                                    sx[k], (((it->second * candScale[k]) / resScale[c]) * colLocalScale[k]) * invScale);
                            }
                        }
                    }
                    if (isStrictByproductStage1) {
                        addLinearUpperBoundRow(
                            *snapLp, costByp, sx, su, ss, stage1Obj + strictBypTol + extraRelax,
                            &colLocalScale, &rowLocalScale, &rowLocalScale);
                    }
                    if (useRelaxedBudget) {
                        addLinearUpperBoundRow(
                            *snapLp, relPrimaryCost, sx, su, ss, primaryBudgetUb,
                            &colLocalScale, &rowLocalScale, &rowLocalScale);
                    }
                    if (lockStage2ByproductsAtZeroTau) {
                        addLinearUpperBoundRow(
                            *snapLp, costByp, sx, su, ss, unguardedStage2BypVal + stage2BypTol + extraRelax,
                            &colLocalScale, &rowLocalScale, &rowLocalScale);
                    }
                    LpTerms snapTerms;
                    const LinearCost& snapBaseCost = isDiscretePrimary ? costMach : relPrimaryCost;
                    for (size_t k = 0; k < numCands; ++k) {
                        if (sx[k] != nullptr && snapBaseCost.x[k] != 0.0) {
                            snapTerms.emplace_back(sx[k], snapBaseCost.x[k] * colLocalScale[k]);
                        }
                        if (sx[k] != nullptr && costByp.x[k] != 0.0) {
                            snapTerms.emplace_back(sx[k], 1e-3 * costByp.x[k] * colLocalScale[k]);
                        }
                    }
                    for (size_t c = 0; c < numConeRes; ++c) {
                        const double rSc = rowLocalScale[c];
                        if (su[c] != nullptr && snapBaseCost.u[c] != 0.0) {
                            snapTerms.emplace_back(su[c], snapBaseCost.u[c] * rSc);
                        }
                        if (ss[c] != nullptr && (snapBaseCost.s[c] != 0.0 || costByp.s[c] != 0.0)) {
                            snapTerms.emplace_back(ss[c], (snapBaseCost.s[c] + 1e-3 * costByp.s[c]) * rSc);
                        }
                    }
                    double snapObj = 0.0;
                    if (!snapTerms.empty() &&
                        solveMinimizeStage(*snapLp, snapTerms, snapObj, nullptr,
                                           /*allowFeasTolRelaxOnInfeasible=*/false,
                                           /*maxTotalMs=*/250) == MPSolver::OPTIMAL) {
                        std::vector<double> candHX(numCands, 0.0);
                        std::vector<double> candHU(numConeRes, 0.0);
                        std::vector<double> candHS(numConeRes, 0.0);
                        for (size_t k = 0; k < numCands; ++k) {
                            if (sx[k] != nullptr && std::isfinite(sx[k]->solution_value())) {
                                candHX[k] = std::clamp(sx[k]->solution_value(), mx[k]->lb(), mx[k]->ub());
                            }
                        }
                        for (size_t c = 0; c < numConeRes; ++c) {
                            if (su[c] != nullptr && std::isfinite(su[c]->solution_value())) {
                                candHU[c] = std::clamp(su[c]->solution_value(), mu[c]->lb(), mu[c]->ub());
                            }
                            if (ss[c] != nullptr && std::isfinite(ss[c]->solution_value())) {
                                candHS[c] = std::clamp(ss[c]->solution_value(), ms[c]->lb(), ms[c]->ub());
                            }
                        }
                        const double candRes = computeMaxLocalEqResidual(candHX, candHU, candHS);
                        if (candRes < maxLocalRes) {
                            hXLocal = std::move(candHX);
                            hULocal = std::move(candHU);
                            hSLocal = std::move(candHS);
                            maxLocalRes = candRes;
                            for (size_t k = 0; k < numCands; ++k) {
                                if (mx[k] == nullptr) continue;
                                if (hXLocal[k] > 1e-12) {
                                    yHintLocal[k] = 1.0;
                                    const double mf = std::max(1e-12, candMachFactor[k]);
                                    nHintLocal[k] = std::clamp(
                                        std::max(1.0, std::ceil(std::max(0.0, mf * (hXLocal[k] * colLocalScale[k]) - 1e-5))),
                                        1.0, nMaxMilp[k]);
                                } else {
                                    yHintLocal[k] = 0.0;
                                    nHintLocal[k] = 0.0;
                                }
                            }
                        }
                    }
                }
            }

            // Compute warm-start objective estimate BEFORE OBBT so the optional continuous
            // cutoff row can tighten bounds safely without ever cutting off the incumbent.
            double hintObjEst = 0.0;
            for (size_t k = 0; k < numCands; ++k) {
                if (mx[k] == nullptr) continue;
                hintObjEst += mObj->GetCoefficient(mx[k]) * hXLocal[k];
                hintObjEst += mObj->GetCoefficient(my[k]) * yHintLocal[k];
                if (mn[k] != nullptr) {
                    hintObjEst += mObj->GetCoefficient(mn[k]) * nHintLocal[k];
                }
            }
            for (size_t c = 0; c < numConeRes; ++c) {
                if (mu[c] != nullptr) hintObjEst += mObj->GetCoefficient(mu[c]) * hULocal[c];
                if (ms[c] != nullptr) hintObjEst += mObj->GetCoefficient(ms[c]) * hSLocal[c];
            }

            // Exact Subset OBBT (Lossless Big-M Tightening) using a single warm-started GLOP LP
            // strictly over subsetMask in the local equilibrated coordinate frame.
            if (useRcBounds) {
                std::vector<size_t> obbtCands;
                obbtCands.reserve(subsetCount);
                for (size_t k = 0; k < numCands; ++k) {
                    const bool isActiveHint = (hintX[k] > kScaledZeroEps);
                    if (mx[k] != nullptr && xUbLocal[k] > (isActiveHint ? 10.0 : 25.0)) {
                        obbtCands.push_back(k);
                    }
                }
                if (!obbtCands.empty()) {
                    const absl::Time tObbtStart = absl::Now();
                    const size_t obbtCap = (subsetCount <= 160) ? 64 : 32;
                    const double obbtEmergencyMs = std::min(400.0, std::max(250.0, timeLimitMs * 0.40));
                    std::sort(obbtCands.begin(), obbtCands.end(), [&](size_t a, size_t b) {
                        const bool aa = (hintX[a] > kScaledZeroEps);
                        const bool ab = (hintX[b] > kScaledZeroEps);
                        if (aa != ab) return aa > ab;
                        if (std::abs(xUbLocal[a] - xUbLocal[b]) > 1e-6) return xUbLocal[a] > xUbLocal[b];
                        return a < b;
                    });

                    auto obbtLp = createGlopSolver("ProductionGeneratorMilpObbt");
                    if (obbtLp) {
                        std::vector<MPVariable*> ox(numCands, nullptr);
                        std::vector<MPVariable*> ou(numConeRes, nullptr);
                        std::vector<MPVariable*> os(numConeRes, nullptr);
                        for (size_t k = 0; k < numCands; ++k) {
                            if (mx[k] != nullptr) {
                                ox[k] = obbtLp->MakeNumVar(0.0, xUbLocal[k], "ox_" + std::to_string(k));
                            }
                        }
                        for (size_t c = 0; c < numConeRes; ++c) {
                            if (!usedConeRes[c]) continue;
                            if (mu[c] != nullptr) {
                                ou[c] = obbtLp->MakeNumVar(mu[c]->lb(), mu[c]->ub(), "ou_" + std::to_string(c));
                            }
                            if (ms[c] != nullptr) {
                                os[c] = obbtLp->MakeNumVar(ms[c]->lb(), ms[c]->ub(), "os_" + std::to_string(c));
                            }
                        }
                        for (size_t c = 0; c < numConeRes; ++c) {
                            if (!usedConeRes[c]) continue;
                            const double invRow = 1.0 / rowLocalScale[c];
                            const double rhs = (demandByCone[c] / resScale[c]) * invRow;
                            MPConstraint* row = obbtLp->MakeRowConstraint(rhs, rhs);
                            if (ou[c] != nullptr) row->SetCoefficient(ou[c], 1.0);
                            for (const auto& [k, coeff] : rowNetTerms[c]) {
                                if (ox[k] != nullptr) {
                                    const double sc = coeff * (colLocalScale[k] * invRow);
                                    if (std::abs(sc) >= 1e-11) row->SetCoefficient(ox[k], sc);
                                }
                            }
                            if (os[c] != nullptr) row->SetCoefficient(os[c], -1.0);
                        }
                        for (size_t c = 0; c < numConeRes; ++c) {
                            if (!usedConeRes[c] || extractorsByCone[c].empty()) continue;
                            const uint32_t resIdx = coneResources[c];
                            if (inputUnlimited[resIdx]) continue;
                            bool anyExt = false;
                            double maxCoeff = std::max(1.0, rowLocalScale[c]);
                            for (size_t k : extractorsByCone[c]) {
                                if (ox[k] == nullptr) continue;
                                anyExt = true;
                                auto it = candidates[k].out_amounts.find(resIdx);
                                if (it != candidates[k].out_amounts.end()) {
                                    maxCoeff = std::max(
                                        maxCoeff, ((it->second * candScale[k]) / resScale[c]) * colLocalScale[k]);
                                }
                            }
                            if (!anyExt && ou[c] == nullptr) continue;
                            const double invScale = 1.0 / maxCoeff;
                            const double rhs = (inputCap[resIdx] / resScale[c]) * invScale * (1.0 + 1e-4);
                            MPConstraint* capRow = obbtLp->MakeRowConstraint(-kInf, rhs);
                            if (ou[c] != nullptr) capRow->SetCoefficient(ou[c], invScale * rowLocalScale[c]);
                            for (size_t k : extractorsByCone[c]) {
                                if (ox[k] == nullptr) continue;
                                auto it = candidates[k].out_amounts.find(resIdx);
                                if (it != candidates[k].out_amounts.end() && it->second > kZeroEps) {
                                    capRow->SetCoefficient(
                                        ox[k], (((it->second * candScale[k]) / resScale[c]) * colLocalScale[k]) * invScale);
                                }
                            }
                        }
                        if (isStrictByproductStage1) {
                            addLinearUpperBoundRow(
                                *obbtLp, costByp, ox, ou, os,
                                (stage1Obj + strictBypTol + extraRelax) * (1.0 + 1e-4) + 1e-7,
                                &colLocalScale, &rowLocalScale, &rowLocalScale);
                        }
                        if (useRelaxedBudget) {
                            addLinearUpperBoundRow(
                                *obbtLp, relPrimaryCost, ox, ou, os,
                                primaryBudgetUb * (1.0 + 1e-4) + 1e-7,
                                &colLocalScale, &rowLocalScale, &rowLocalScale);
                        }
                        if (lockStage2ByproductsAtZeroTau) {
                            addLinearUpperBoundRow(
                                *obbtLp, costByp, ox, ou, os,
                                (unguardedStage2BypVal + stage2BypTol + extraRelax) * (1.0 + 1e-4) + 1e-7,
                                &colLocalScale, &rowLocalScale, &rowLocalScale);
                        }
                        // Continuous objective cutoff row (100% lossless when all obj coeffs >= 0)
                        if (relaxedPrimaryAllNonNeg && maxLocalRes <= feasTol * 0.9 &&
                            std::isfinite(hintObjEst) && hintObjEst > 0.0) {
                            bool allContObjNonNeg = true;
                            double maxObjC = 0.0;
                            for (size_t k = 0; k < numCands && allContObjNonNeg; ++k) {
                                if (ox[k] == nullptr) continue;
                                const double cVal = mObj->GetCoefficient(mx[k]);
                                if (cVal < -1e-12 || !std::isfinite(cVal)) allContObjNonNeg = false;
                                maxObjC = std::max(maxObjC, cVal);
                                if (mObj->GetCoefficient(my[k]) < -1e-12) allContObjNonNeg = false;
                                if (mn[k] != nullptr && mObj->GetCoefficient(mn[k]) < -1e-12) allContObjNonNeg = false;
                            }
                            for (size_t c = 0; c < numConeRes && allContObjNonNeg; ++c) {
                                if (ou[c] != nullptr) {
                                    const double cVal = mObj->GetCoefficient(mu[c]);
                                    if (cVal < -1e-12 || !std::isfinite(cVal)) allContObjNonNeg = false;
                                    maxObjC = std::max(maxObjC, cVal);
                                }
                                if (os[c] != nullptr) {
                                    const double cVal = mObj->GetCoefficient(ms[c]);
                                    if (cVal < -1e-12 || !std::isfinite(cVal)) allContObjNonNeg = false;
                                    maxObjC = std::max(maxObjC, cVal);
                                }
                            }
                            if (allContObjNonNeg && maxObjC > 0.0) {
                                const double cutUb = hintObjEst * 1.02 + 1.0;
                                const double invCut = 1.0 / std::max(cutUb, maxObjC * 1e-6);
                                MPConstraint* cutRow = obbtLp->MakeRowConstraint(-kInf, cutUb * invCut);
                                for (size_t k = 0; k < numCands; ++k) {
                                    if (ox[k] == nullptr) continue;
                                    const double sc = mObj->GetCoefficient(mx[k]) * invCut;
                                    if (sc > 1e-10) cutRow->SetCoefficient(ox[k], sc);
                                }
                                for (size_t c = 0; c < numConeRes; ++c) {
                                    if (ou[c] != nullptr) {
                                        const double sc = mObj->GetCoefficient(mu[c]) * invCut;
                                        if (sc > 1e-10) cutRow->SetCoefficient(ou[c], sc);
                                    }
                                    if (os[c] != nullptr) {
                                        const double sc = mObj->GetCoefficient(ms[c]) * invCut;
                                        if (sc > 1e-10) cutRow->SetCoefficient(os[c], sc);
                                    }
                                }
                            }
                        }

                        auto* obbtObj = obbtLp->MutableObjective();
                        size_t obbtSolves = 0;
                        size_t obbtTightened = 0;
                        for (size_t k : obbtCands) {
                            if (obbtSolves >= obbtCap || isCancelled(cancelFlag)) break;
                            if (absl::ToDoubleMilliseconds(absl::Now() - tObbtStart) > obbtEmergencyMs) break;
                            obbtObj->Clear();
                            obbtObj->SetOptimizationDirection(true);
                            obbtObj->SetCoefficient(ox[k], 1.0);
                            obbtLp->SetTimeLimit(absl::Milliseconds(100));
                            const MPSolver::ResultStatus ost = obbtLp->Solve();
                            if (ost == MPSolver::INFEASIBLE || ost == MPSolver::ABNORMAL) {
                                break;
                            }
                            ++obbtSolves;
                            if (ost == MPSolver::OPTIMAL) {
                                const double maxLoc = ox[k]->solution_value();
                                if (std::isfinite(maxLoc) && maxLoc >= 0.0) {
                                    const double hintLoc =
                                        std::isfinite(hintX[k]) ? (hintX[k] / colLocalScale[k]) : 0.0;
                                    const double tightLoc = std::max(hintLoc * 1.05, maxLoc * 1.05 + 1e-5);
                                    if (tightLoc < xUbLocal[k]) {
                                        xUbLocal[k] = tightLoc;
                                        xUbMilp[k] = tightLoc * colLocalScale[k];
                                        mx[k]->SetUB(xUbLocal[k]);
                                        hXLocal[k] = std::min(hXLocal[k], xUbLocal[k]);
                                        nMaxMilp[k] = std::min(
                                            nMaxMilp[k],
                                            std::max({1.0, nHintLocal[k],
                                                      std::ceil(candMachFactor[k] * xUbMilp[k] + 1.0)}));
                                        if (mn[k] != nullptr) {
                                            mn[k]->SetUB(nMaxMilp[k]);
                                        }
                                        ++obbtTightened;
                                    }
                                }
                            }
                        }
                        VLOG(1) << "ProductionGenerator: OBBT tightened " << obbtTightened << "/"
                                << obbtSolves << " bounds in "
                                << absl::ToDoubleMilliseconds(absl::Now() - tObbtStart) << "ms";
                    }
                }
            }

            // Candidate discrete linking constraints (row-normalized to [-1, 1]) using OBBT-tightened bounds
            for (size_t k = 0; k < numCands; ++k) {
                if (mx[k] == nullptr) continue;
                if (useIntegerBuiltVars) {
                    const double nMaxK = std::max(1.0, nMaxMilp[k]);
                    MPConstraint* actRow = milp.MakeRowConstraint(-kInf, 0.0);
                    actRow->SetCoefficient(mn[k], 1.0 / nMaxK);
                    actRow->SetCoefficient(my[k], -1.0);

                    MPConstraint* floorRow = milp.MakeRowConstraint(0.0, kInf);
                    floorRow->SetCoefficient(mn[k], 1.0);
                    floorRow->SetCoefficient(my[k], -1.0);

                    const double mfLocal = candMachFactor[k] * colLocalScale[k];
                    const double rowNorm = std::max(1.0, mfLocal);
                    MPConstraint* ceilRow = milp.MakeRowConstraint(0.0, kInf);
                    ceilRow->SetCoefficient(mn[k], 1.0 / rowNorm);
                    ceilRow->SetCoefficient(my[k], 1e-6 / rowNorm);
                    ceilRow->SetCoefficient(mx[k], -mfLocal / rowNorm);
                } else {
                    MPConstraint* actRow = milp.MakeRowConstraint(-kInf, 0.0);
                    if (xUbLocal[k] >= 1e-7 && xUbLocal[k] <= 1e8) {
                        actRow->SetCoefficient(mx[k], 1.0 / xUbLocal[k]);
                        actRow->SetCoefficient(my[k], -1.0);
                    } else if (xUbLocal[k] > 1e8) {
                        constexpr double kMinActCoeff = 1e-8;
                        actRow->SetCoefficient(mx[k], kMinActCoeff);
                        actRow->SetCoefficient(my[k], -std::min(xUbLocal[k] * kMinActCoeff, 1e6));
                    } else {
                        constexpr double kMaxActRowScale = 1e7;
                        const double s = std::min(1.0 / std::max(1e-18, xUbLocal[k]), kMaxActRowScale);
                        actRow->SetCoefficient(mx[k], s);
                        actRow->SetCoefficient(my[k], -xUbLocal[k] * s);
                    }
                }
            }

            // Provide warm-start hint for backends that support it safely (skip HiGHS due to OR-Tools 9.14 bug)
            if (milpChoice.type != MPSolver::HIGHS_MIXED_INTEGER_PROGRAMMING) {
                const double hintTol = feasTol * 0.9;
                bool hintOk = (maxLocalRes <= hintTol);
                if (hintOk) {
                    // Check linking actRows, extractor cap rows, and budget upper bounds
                    for (size_t k = 0; k < numCands && hintOk; ++k) {
                        if (mx[k] == nullptr) continue;
                        if (useIntegerBuiltVars) {
                            if (nHintLocal[k] > nMaxMilp[k] * yHintLocal[k] + hintTol) hintOk = false;
                            if (nHintLocal[k] + hintTol < yHintLocal[k]) hintOk = false;
                            const double mfLocal = candMachFactor[k] * colLocalScale[k];
                            if (nHintLocal[k] + 1e-6 * yHintLocal[k] + hintTol * std::max(1.0, mfLocal) <
                                mfLocal * hXLocal[k]) {
                                hintOk = false;
                            }
                        } else if (xUbLocal[k] >= 1e-7) {
                            if (hXLocal[k] / xUbLocal[k] - yHintLocal[k] > hintTol) hintOk = false;
                        } else {
                            constexpr double kMaxActRowScale = 1e7;
                            const double s = std::min(1.0 / std::max(1e-18, xUbLocal[k]), kMaxActRowScale);
                            if (hXLocal[k] * s - xUbLocal[k] * s * yHintLocal[k] > hintTol) hintOk = false;
                        }
                    }
                }
                if (hintOk) {
                    for (size_t c = 0; c < numConeRes && hintOk; ++c) {
                        if (!usedConeRes[c] || extractorsByCone[c].empty()) continue;
                        const uint32_t resIdx = coneResources[c];
                        if (inputUnlimited[resIdx]) continue;
                        double maxCoeff = std::max(1.0, rowLocalScale[c]);
                        for (size_t k : extractorsByCone[c]) {
                            if (mx[k] == nullptr) continue;
                            auto it = candidates[k].out_amounts.find(resIdx);
                            if (it != candidates[k].out_amounts.end()) {
                                maxCoeff = std::max(
                                    maxCoeff, ((it->second * candScale[k]) / resScale[c]) * colLocalScale[k]);
                            }
                        }
                        const double invScale = 1.0 / maxCoeff;
                        double lhs = (mu[c] != nullptr) ? (hULocal[c] * rowLocalScale[c] * invScale) : 0.0;
                        for (size_t k : extractorsByCone[c]) {
                            if (mx[k] == nullptr) continue;
                            auto it = candidates[k].out_amounts.find(resIdx);
                            if (it != candidates[k].out_amounts.end() && it->second > kZeroEps) {
                                lhs += (((it->second * candScale[k]) / resScale[c]) * colLocalScale[k]) * invScale * hXLocal[k];
                            }
                        }
                        const double rhs = (inputCap[resIdx] / resScale[c]) * invScale;
                        if (lhs > rhs + hintTol) hintOk = false;
                    }
                }
                auto checkBudgetHint = [&](const LinearCost& lc, double ub) -> bool {
                    double maxAbs = 0.0;
                    bool allNonNeg = true;
                    for (size_t k = 0; k < lc.x.size() && k < numCands; ++k) {
                        if (mx[k] != nullptr && std::isfinite(lc.x[k]) && lc.x[k] != 0.0) {
                            const double eff = lc.x[k] * colLocalScale[k];
                            maxAbs = std::max(maxAbs, std::abs(eff));
                            if (eff < 0.0) allNonNeg = false;
                        }
                    }
                    for (size_t c = 0; c < lc.u.size() && c < numConeRes; ++c) {
                        if (mu[c] != nullptr && std::isfinite(lc.u[c]) && lc.u[c] != 0.0) {
                            const double eff = lc.u[c] * rowLocalScale[c];
                            maxAbs = std::max(maxAbs, std::abs(eff));
                            if (eff < 0.0) allNonNeg = false;
                        }
                    }
                    for (size_t c = 0; c < lc.s.size() && c < numConeRes; ++c) {
                        if (ms[c] != nullptr && std::isfinite(lc.s[c]) && lc.s[c] != 0.0) {
                            const double eff = lc.s[c] * rowLocalScale[c];
                            maxAbs = std::max(maxAbs, std::abs(eff));
                            if (eff < 0.0) allNonNeg = false;
                        }
                    }
                    if (maxAbs <= 0.0 || !std::isfinite(ub)) return true;
                    const double invScale = (allNonNeg && ub > 1e-12)
                        ? (1.0 / std::max(ub, maxAbs * 1e-6))
                        : (1.0 / maxAbs);
                    double lhs = 0.0;
                    for (size_t k = 0; k < lc.x.size() && k < numCands; ++k) {
                        if (mx[k] != nullptr && std::isfinite(lc.x[k]) && lc.x[k] != 0.0) {
                            const double sc = (lc.x[k] * colLocalScale[k]) * invScale;
                            if (std::abs(sc) > 1e-10) lhs += sc * hXLocal[k];
                        }
                    }
                    for (size_t c = 0; c < lc.u.size() && c < numConeRes; ++c) {
                        if (mu[c] != nullptr && std::isfinite(lc.u[c]) && lc.u[c] != 0.0) {
                            const double sc = (lc.u[c] * rowLocalScale[c]) * invScale;
                            if (std::abs(sc) > 1e-10) lhs += sc * hULocal[c];
                        }
                    }
                    for (size_t c = 0; c < lc.s.size() && c < numConeRes; ++c) {
                        if (ms[c] != nullptr && std::isfinite(lc.s[c]) && lc.s[c] != 0.0) {
                            const double sc = (lc.s[c] * rowLocalScale[c]) * invScale;
                            if (std::abs(sc) > 1e-10) lhs += sc * hSLocal[c];
                        }
                    }
                    return lhs <= ub * invScale + hintTol;
                };
                if (hintOk && isStrictByproductStage1) {
                    hintOk = checkBudgetHint(costByp, stage1Obj + strictBypTol + extraRelax);
                }
                if (hintOk && useRelaxedBudget) {
                    hintOk = checkBudgetHint(relPrimaryCost, primaryBudgetUb);
                }
                if (hintOk && lockStage2ByproductsAtZeroTau) {
                    hintOk = checkBudgetHint(costByp, unguardedStage2BypVal + stage2BypTol + extraRelax);
                }
                if (hintOk) {
                    std::vector<std::pair<const MPVariable*, double>> hint;
                    hint.reserve(subsetCount * (useIntegerBuiltVars ? 3 : 2) + numConeRes * 2);
                    for (size_t k = 0; k < numCands; ++k) {
                        if (mx[k] == nullptr) continue;
                        hint.emplace_back(mx[k], hXLocal[k]);
                        hint.emplace_back(my[k], yHintLocal[k]);
                        if (mn[k] != nullptr) {
                            hint.emplace_back(mn[k], nHintLocal[k]);
                        }
                    }
                    for (size_t c = 0; c < numConeRes; ++c) {
                        if (mu[c] != nullptr) hint.emplace_back(mu[c], hULocal[c]);
                        if (ms[c] != nullptr) hint.emplace_back(ms[c], hSLocal[c]);
                    }
                    milp.SetHint(hint);
                } else {
                    VLOG(1) << "ProductionGenerator: skipping MILP warm-start hint (maxLocalRes="
                            << maxLocalRes << ", feasTol=" << feasTol << ").";
                }
            }

            // Dynamic node-aware MIP gap: keep tight gap on small single-stage solves; on
            // narrowed/large two-stage models, floor the gap at 0.5% (Stage 1) / 0.3% (Stage 2)
            // so 200+ node factories do not collapse to 0.04% while medium factories stay below 1 node.
            const double nodeWeightEst =
                (req.objective == GeneratorObjectiveKind::MinimizeNodes)
                    ? 1.0
                    : (req.objective == GeneratorObjectiveKind::MinimizeMachines
                           ? (useIntegerBuiltVars ? 0.25 : 1.10)
                           : std::max(0.5, lambda));
            double effectiveMipGap = 0.0;
            if (modelSize == MilpModelSize::Small) {
                effectiveMipGap = std::clamp(
                    std::min(relativeMipGap, (0.5 * nodeWeightEst) / std::max(1.0, hintObjEst)),
                    1e-6, 0.5);
            } else if (req.objective == GeneratorObjectiveKind::MinimizeMachines ||
                       req.objective == GeneratorObjectiveKind::MinimizeNodes) {
                effectiveMipGap = std::clamp(
                    std::min(relativeMipGap, std::max(0.002, (0.5 * nodeWeightEst) / std::max(1.0, hintObjEst))),
                    1e-5, 0.5);
            } else {
                const double gapFloor = (relativeMipGap >= 0.009) ? 0.005 : 0.003;
                effectiveMipGap = std::clamp(
                    std::min(relativeMipGap, std::max(gapFloor, (0.5 * nodeWeightEst) / std::max(1.0, hintObjEst))),
                    1e-5, 0.5);
            }

            bool usedProtoResp = false;
            operations_research::MPSolutionResponse protoResp;
            if (milpChoice.type == MPSolver::SCIP_MIXED_INTEGER_PROGRAMMING) {
                operations_research::MPModelRequest mpReq;
                mpReq.set_solver_type(
                    operations_research::MPModelRequest::SCIP_MIXED_INTEGER_PROGRAMMING);
                mpReq.set_enable_internal_solver_output(false);
                mpReq.set_solver_time_limit_seconds(
                    static_cast<double>(milpChoice.time_limit_ms) * 1e-3);
                std::string protoScipParams = milpChoice.scip_params;
                if (!protoScipParams.empty() && protoScipParams.back() != '\n') {
                    protoScipParams.push_back('\n');
                }
                char gapBuf[64];
                std::snprintf(gapBuf, sizeof(gapBuf), "limits/gap = %.12g\n", effectiveMipGap);
                protoScipParams += gapBuf;
                mpReq.set_solver_specific_parameters(protoScipParams);

                operations_research::MPModelProto* modelProto = mpReq.mutable_model();
                milp.ExportModelToProto(modelProto);

                // Canonicalize constraint and hint term orders by ascending variable index so
                // OR-Tools' internal absl::flat_hash_map<const MPVariable*, double> ASLR hash
                // randomization never changes the order SCIP receives nonzeros.
                std::vector<std::pair<int32_t, double>> terms;
                for (int ci = 0; ci < modelProto->constraint_size(); ++ci) {
                    auto* ct = modelProto->mutable_constraint(ci);
                    const int nnz = ct->var_index_size();
                    if (nnz <= 1 || nnz != ct->coefficient_size()) continue;
                    terms.clear();
                    terms.reserve(static_cast<size_t>(nnz));
                    for (int j = 0; j < nnz; ++j) {
                        terms.emplace_back(ct->var_index(j), ct->coefficient(j));
                    }
                    std::sort(terms.begin(), terms.end(),
                              [](const auto& a, const auto& b) { return a.first < b.first; });
                    for (int j = 0; j < nnz; ++j) {
                        ct->set_var_index(j, terms[static_cast<size_t>(j)].first);
                        ct->set_coefficient(j, terms[static_cast<size_t>(j)].second);
                    }
                }
                if (modelProto->has_solution_hint()) {
                    auto* hintProto = modelProto->mutable_solution_hint();
                    const int hNnz = hintProto->var_index_size();
                    if (hNnz > 1 && hNnz == hintProto->var_value_size()) {
                        terms.clear();
                        terms.reserve(static_cast<size_t>(hNnz));
                        for (int j = 0; j < hNnz; ++j) {
                            terms.emplace_back(hintProto->var_index(j), hintProto->var_value(j));
                        }
                        std::sort(terms.begin(), terms.end(),
                                  [](const auto& a, const auto& b) { return a.first < b.first; });
                        for (int j = 0; j < hNnz; ++j) {
                            hintProto->set_var_index(j, terms[static_cast<size_t>(j)].first);
                            hintProto->set_var_value(j, terms[static_cast<size_t>(j)].second);
                        }
                    }
                }

                protoResp = operations_research::SolveMPModel(std::move(mpReq));
                usedProtoResp = true;
                switch (protoResp.status()) {
                    case operations_research::MPSOLVER_OPTIMAL:
                        out.status = MPSolver::OPTIMAL;
                        break;
                    case operations_research::MPSOLVER_FEASIBLE:
                        out.status = MPSolver::FEASIBLE;
                        break;
                    case operations_research::MPSOLVER_INFEASIBLE:
                        out.status = MPSolver::INFEASIBLE;
                        break;
                    case operations_research::MPSOLVER_UNBOUNDED:
                        out.status = MPSolver::UNBOUNDED;
                        break;
                    case operations_research::MPSOLVER_ABNORMAL:
                        out.status = MPSolver::ABNORMAL;
                        break;
                    case operations_research::MPSOLVER_MODEL_INVALID:
                    case operations_research::MPSOLVER_MODEL_INVALID_SOLUTION_HINT:
                    case operations_research::MPSOLVER_MODEL_INVALID_SOLVER_PARAMETERS:
                        out.status = MPSolver::MODEL_INVALID;
                        break;
                    default:
                        out.status = MPSolver::NOT_SOLVED;
                        break;
                }
                VLOG(1) << "ProductionGenerator: MILP solve status=" << static_cast<int>(out.status)
                        << " bins=" << subsetCount
                        << " obj=" << (out.status == MPSolver::OPTIMAL || out.status == MPSolver::FEASIBLE
                                           ? protoResp.objective_value()
                                           : -1.0)
                        << " gap=" << effectiveMipGap
                        << (protoResp.status_str().empty() ? "" : (" info=" + protoResp.status_str()));
            } else {
                MPSolverParameters mipParams;
                mipParams.SetDoubleParam(
                    MPSolverParameters::RELATIVE_MIP_GAP,
                    effectiveMipGap);
                out.status = milp.Solve(mipParams);
                VLOG(1) << "ProductionGenerator: MILP solve status=" << static_cast<int>(out.status)
                        << " bins=" << subsetCount << " nodes=" << milp.nodes()
                        << " obj=" << (out.status == MPSolver::OPTIMAL || out.status == MPSolver::FEASIBLE
                                           ? milp.Objective().Value()
                                           : -1.0)
                        << " gap=" << effectiveMipGap;
            }

            if (out.status == MPSolver::OPTIMAL || out.status == MPSolver::FEASIBLE) {
                auto rawVarVal = [&](const MPVariable* v) -> double {
                    if (!v) return 0.0;
                    if (usedProtoResp) {
                        const int idx = v->index();
                        return (idx >= 0 && idx < protoResp.variable_value_size())
                                   ? protoResp.variable_value(idx)
                                   : 0.0;
                    }
                    return v->solution_value();
                };
                out.obj_value = usedProtoResp ? protoResp.objective_value() : milp.Objective().Value();
                out.active_support.assign(numCands, 0);
                out.trickle_support.assign(numCands, 0);
                out.built_cap.assign(numCands, 0.0);
                out.x_scaled.assign(numCands, 0.0);
                out.u_scaled.assign(numConeRes, 0.0);
                out.s_scaled.assign(numConeRes, 0.0);

                auto unscaleLocalVar = [&](const MPVariable* v, double scale) -> double {
                    if (!v) return 0.0;
                    const double raw = rawVarVal(v);
                    if (!std::isfinite(raw) || raw <= 0.0) return 0.0;
                    const double val = raw * scale;
                    return (val <= kScaledZeroEps && raw <= kScaledZeroEps) ? 0.0 : val;
                };

                for (size_t k = 0; k < numCands; ++k) {
                    if (mx[k] == nullptr) continue;
                    const double yv = (my[k] != nullptr) ? rawVarVal(my[k]) : 1.0;
                    const double rawXv = rawVarVal(mx[k]);
                    const double xv = unscaleLocalVar(mx[k], colLocalScale[k]);
                    const double mFromX = candMachFactor[k] * xv;
                    const double flowFromX = (xv * candScale[k]) * candMaxPortAmt[k];
                    if (yv >= 0.5 || (std::isfinite(rawXv) && rawXv > 1e-9)) {
                        out.trickle_support[k] = 1;
                    }
                    // Respect SCIP binary decisions (my[k] == 0): ignore any primal feastol leak
                    // on turned-off binaries so Post-MILP Polish eliminates 0.000 ghost nodes.
                    if (yv >= 0.5 && (mFromX > 1e-6 || flowFromX > 1e-6)) {
                        out.active_support[k] = 1;
                        if (mn[k] != nullptr) {
                            const double nRounded = std::round(std::max(0.0, rawVarVal(mn[k])));
                            out.built_cap[k] = std::max({1.0, nRounded, std::ceil(std::max(0.0, mFromX - 1e-5))});
                        } else {
                            out.built_cap[k] = kInf;
                        }
                        out.x_scaled[k] = xv;
                    }
                }
                for (size_t c = 0; c < numConeRes; ++c) {
                    const double rSc = rowLocalScale[c];
                    out.u_scaled[c] = unscaleLocalVar(mu[c], rSc);
                    out.s_scaled[c] = unscaleLocalVar(ms[c], rSc);
                }
            }
            return out;
        };

        // Two-stage MILP pruning on large cones (> 250 surviving binaries):
        //   Stage 1 pre-narrows binaries to the LP support + top-K alternatives per active resource
        //   (with best-machine-per-recipe deduplication and atomic shortest-path spine completion),
        //   allowing SCIP to prove OPTIMAL in < 500 ms and discover cleaner, fewer-node flowcharts.
        //   Stage 2 (if Stage 1 changes the active support and time budget permits) re-centers a
        //   second compact neighborhood around Stage 1's improved incumbent to catch multi-wave
        //   simplifications. Small/medium cones (<= 250 binaries) run exact single-stage MILP.
        constexpr size_t kTwoStageMilpThreshold = 250;
        MilpSolveOutcome bestOut;
        std::optional<MilpSolveOutcome> stage1BackupOut;

        const double hintRes = maxMassBalanceRelResidual(xScaledSol, uScaledSol, sScaledSol);
        double minCandScalePos = std::numeric_limits<double>::infinity();
        double maxCandScalePos = 0.0;
        for (size_t k = 0; k < numCands; ++k) {
            if (survivesX[k] && candScale[k] > 0.0 && std::isfinite(candScale[k])) {
                minCandScalePos = std::min(minCandScalePos, candScale[k]);
                maxCandScalePos = std::max(maxCandScalePos, candScale[k]);
            }
        }
        const bool wideScaleCone =
            (std::isfinite(minCandScalePos) && minCandScalePos > 0.0 &&
             (maxCandScalePos / minCandScalePos) > 1e6);
        const double baseFeasTol = wideScaleCone ? 1e-7 : 1e-8;
        const double initFeasTol = std::clamp(std::max(baseFeasTol, hintRes * 10.0), baseFeasTol, 1e-5);

        // Pre-SCIP LP-guided subtree-aware support pruning: produce a sparser, verified-feasible
        // warm-start incumbent before SCIP node 0 while leaving survivesX untouched so alternatives
        // remain available in the MILP.
        std::vector<double> prunedX = xScaledSol;
        std::vector<double> prunedU = uScaledSol;
        std::vector<double> prunedS = sScaledSol;
        std::vector<uint8_t> prunedSupport = lpSupportMask;
        std::vector<double> prunedBuiltCap(numCands, kInf);
        const double maxAllowedPruneRelRes = std::max(1e-6, hintRes * 5.0);
        if (lpActiveNodes >= 8.0 && !isCancelled(cancelFlag)) {
            const bool useIntBuiltPre =
                (req.objective == GeneratorObjectiveKind::MinimizeMachines) && (lpActiveNodes <= 128.0);
            runFastSupportPruner(
                prunedSupport, prunedBuiltCap, prunedX, prunedU, prunedS,
                useIntBuiltPre, /*maxTrials=*/32, /*timeBudgetMs=*/250.0, maxAllowedPruneRelRes);
            if (maxMassBalanceRelResidual(prunedX, prunedU, prunedS) > maxAllowedPruneRelRes) {
                prunedX = xScaledSol;
                prunedU = uScaledSol;
                prunedS = sScaledSol;
                prunedSupport = lpSupportMask;
            }
        }

        if (preSurvivingCount <= kTwoStageMilpThreshold) {
            const auto remSingleMs = [&]() -> int {
                const int elapsed = static_cast<int>(std::ceil(absl::ToDoubleMilliseconds(absl::Now() - tMilpStart)));
                return req.milp_time_limit_ms - elapsed;
            };
            const MilpModelSize singleSize =
                (largeConeMode || numCands > 250) ? MilpModelSize::Large : MilpModelSize::Small;
            const auto needsMilpRetry = [](MPSolver::ResultStatus st) {
                return st == MPSolver::INFEASIBLE || st == MPSolver::ABNORMAL;
            };
            double prevFeasTol = initFeasTol;
            bool prevRcBounds = true;
            bool prevSafeNum = false;
            constexpr int kSingleStageMaxNodes = 4000;
            bestOut = solveMilpSubset(
                survivesX, prunedX, prunedU, prunedS,
                req.milp_time_limit_ms, singleSize, req.milp_relative_gap,
                prevRcBounds, prevFeasTol, prevSafeNum, kSingleStageMaxNodes);
            if (needsMilpRetry(bestOut.status) && !isCancelled(cancelFlag) && remSingleMs() >= 100) {
                const bool safeNum = (bestOut.status == MPSolver::ABNORMAL);
                prevRcBounds = false;
                prevSafeNum = safeNum;
                bestOut = solveMilpSubset(
                    survivesX, prunedX, prunedU, prunedS,
                    remSingleMs(), singleSize, req.milp_relative_gap,
                    prevRcBounds, prevFeasTol, prevSafeNum, kSingleStageMaxNodes);
            }
            if (needsMilpRetry(bestOut.status) && !isCancelled(cancelFlag) && remSingleMs() >= 100 &&
                (1e-6 > prevFeasTol || !prevSafeNum)) {
                prevFeasTol = std::max(prevFeasTol, 1e-6);
                prevRcBounds = false;
                prevSafeNum = true;
                bestOut = solveMilpSubset(
                    survivesX, prunedX, prunedU, prunedS,
                    remSingleMs(), singleSize, req.milp_relative_gap,
                    prevRcBounds, prevFeasTol, prevSafeNum, kSingleStageMaxNodes);
            }
            if (needsMilpRetry(bestOut.status) && !isCancelled(cancelFlag) && remSingleMs() >= 100 &&
                1e-5 > prevFeasTol) {
                prevFeasTol = 1e-5;
                prevRcBounds = false;
                prevSafeNum = true;
                bestOut = solveMilpSubset(
                    survivesX, prunedX, prunedU, prunedS,
                    remSingleMs(), singleSize, req.milp_relative_gap,
                    prevRcBounds, prevFeasTol, prevSafeNum, kSingleStageMaxNodes);
            }
        } else {
            // Precompute per-candidate incidence, normalized primary reduced costs, and best-machine-per-recipe
            const CapturedReducedCosts& rcPrimary = isStrictByproductStage1 ? rcStage2 : rcStage1;
            const double rcNormDenom = std::max(1e-12, primaryBudgetDelta);
            std::vector<double> candRcNorm(numCands, 0.0);
            if (rcPrimary.valid) {
                for (size_t k = 0; k < numCands; ++k) {
                    candRcNorm[k] = std::max(0.0, rcPrimary.x[k]) / rcNormDenom;
                }
            }

            std::vector<std::vector<size_t>> candInSlots(numCands);
            std::vector<std::vector<size_t>> candOutSlots(numCands);
            for (size_t c = 0; c < numConeRes; ++c) {
                for (const auto& [k, coeff] : rowNetTerms[c]) {
                    if (!survivesX[k]) continue;
                    if (coeff < -1e-12) {
                        candInSlots[k].push_back(c);
                    } else if (coeff > 1e-12) {
                        candOutSlots[k].push_back(c);
                    }
                }
            }

            std::vector<uint8_t> extSupplyPossible(numConeRes, 0);
            for (size_t c = 0; c < numConeRes; ++c) {
                if (hasExternalVar[c] && uUbRc[c] > kScaledZeroEps) {
                    extSupplyPossible[c] = 1;
                }
            }

            std::vector<uint8_t> candHasOrphanIn(numCands, 0);
            for (size_t k = 0; k < numCands; ++k) {
                if (!survivesX[k]) continue;
                for (size_t inC : candInSlots[k]) {
                    if (costOrphanRaw.u[inC] > 0.0) {
                        candHasOrphanIn[k] = 1;
                        break;
                    }
                }
            }

            // Pick best 1 machine/variant per (recipe, proportional-stoichiometry class)
            // (or up to 3 when metric/power-sensitive: fastest + lowest metric/power + best
            // balanced speed/power tradeoff) so mid-tier options (e.g. MV/HV) survive MILP narrowing.
            const bool balancedPowerSensitive =
                (req.objective == GeneratorObjectiveKind::Balanced && !costPower.empty());
            const bool metricSensitive =
                balancedPowerSensitive ||
                (!req.objective_metric_id.empty() &&
                 (req.objective == GeneratorObjectiveKind::MinimizeMetric ||
                  (req.objective == GeneratorObjectiveKind::CustomWeighted && req.weights.metric_weight > 0.0)));
            const LinearCost& sensCost = balancedPowerSensitive ? costPower : costMetric;

            std::unordered_map<uint32_t, std::vector<size_t>> candsByRecipe;
            candsByRecipe.reserve(finalConeRecipes.size());
            for (size_t k = 0; k < numCands; ++k) {
                if (survivesX[k]) {
                    candsByRecipe[candidates[k].recipe_idx].push_back(k);
                }
            }

            std::vector<uint8_t> candBestPerRecipe(numCands, 0);
            for (const auto& [_, rCands] : candsByRecipe) {
                if (rCands.empty()) continue;
                std::vector<std::vector<size_t>> stoichGroups;
                for (size_t k : rCands) {
                    bool matched = false;
                    for (auto& grp : stoichGroups) {
                        double alpha = 1.0;
                        if (checkProportionalCandidateStoich(candidates[k], candidates[grp.front()], alpha)) {
                            grp.push_back(k);
                            matched = true;
                            break;
                        }
                    }
                    if (!matched) {
                        stoichGroups.push_back({k});
                    }
                }
                for (const auto& grp : stoichGroups) {
                    auto bestSpeedIt = std::min_element(grp.begin(), grp.end(), [&](size_t a, size_t b) {
                        const double fa = candMachFactor[a];
                        const double fb = candMachFactor[b];
                        if (std::abs(fa - fb) > 1e-12 * std::max(1.0, std::max(fa, fb))) return fa < fb;
                        if (candidates[a].is_preferred_machine != candidates[b].is_preferred_machine) {
                            return candidates[a].is_preferred_machine > candidates[b].is_preferred_machine;
                        }
                        return a < b;
                    });
                    candBestPerRecipe[*bestSpeedIt] = 1;

                    if (metricSensitive) {
                        auto bestMetIt = std::min_element(grp.begin(), grp.end(), [&](size_t a, size_t b) {
                            const double ma = sensCost.x[a];
                            const double mb = sensCost.x[b];
                            if (std::abs(ma - mb) > 1e-12 * std::max(1.0, std::max(ma, mb))) return ma < mb;
                            return candMachFactor[a] < candMachFactor[b];
                        });
                        candBestPerRecipe[*bestMetIt] = 1;

                        if (balancedPowerSensitive && balancedPowerAlpha > 0.0) {
                            auto bestBalIt = std::min_element(grp.begin(), grp.end(), [&](size_t a, size_t b) {
                                const double ca = balancedMachAlpha * costMach.x[a] + balancedPowerAlpha * costPower.x[a];
                                const double cb = balancedMachAlpha * costMach.x[b] + balancedPowerAlpha * costPower.x[b];
                                if (std::abs(ca - cb) > 1e-12 * std::max(1.0, std::max(ca, cb))) return ca < cb;
                                return candMachFactor[a] < candMachFactor[b];
                            });
                            candBestPerRecipe[*bestBalIt] = 1;
                        }
                    }
                    bool hasVaryingComplexity = false;
                    const double firstCW = candidates[grp.front()].complexity_weight;
                    for (size_t idx : grp) {
                        if (std::abs(candidates[idx].complexity_weight - firstCW) >
                            1e-9 * std::max(1.0, std::max(firstCW, candidates[idx].complexity_weight))) {
                            hasVaryingComplexity = true;
                            break;
                        }
                    }
                    if (hasVaryingComplexity) {
                        auto bestSimpIt = std::min_element(grp.begin(), grp.end(), [&](size_t a, size_t b) {
                            const double wa = candidates[a].complexity_weight;
                            const double wb = candidates[b].complexity_weight;
                            if (std::abs(wa - wb) > 1e-9 * std::max(1.0, std::max(wa, wb))) return wa < wb;
                            return candMachFactor[a] < candMachFactor[b];
                        });
                        candBestPerRecipe[*bestSimpIt] = 1;
                    }
                }
            }

            std::vector<std::vector<size_t>> survProducersByCone(numConeRes);
            std::vector<std::vector<size_t>> survConsumersByCone(numConeRes);
            std::vector<std::vector<size_t>> survDisposalsByCone(numConeRes);
            for (size_t k = 0; k < numCands; ++k) {
                if (!survivesX[k] || !candBestPerRecipe[k]) continue;
                if (candidates[k].is_disposal) {
                    for (size_t inC : candInSlots[k]) {
                        survDisposalsByCone[inC].push_back(k);
                    }
                    continue;
                }
                for (size_t outC : candOutSlots[k]) {
                    survProducersByCone[outC].push_back(k);
                }
                for (size_t inC : candInSlots[k]) {
                    survConsumersByCone[inC].push_back(k);
                }
            }

            auto selectNarrowedMilpSubset = [&](const std::vector<double>& incX,
                                                const std::vector<double>& incU,
                                                const std::vector<double>& incS,
                                                size_t maxBinaries,
                                                size_t topKDirect,
                                                size_t topKMultiStep) -> std::vector<uint8_t> {
                std::vector<uint8_t> subset(numCands, 0);
                std::vector<uint8_t> isIncActive(numCands, 0);
                size_t subsetCount = 0;

                auto addToSubset = [&](size_t k) -> bool {
                    if (!survivesX[k] || subset[k]) return false;
                    subset[k] = 1;
                    ++subsetCount;
                    return true;
                };

                // 1. Always retain 100% of incumbent active support (guarantees feasible warm-start)
                std::vector<uint8_t> activeRes(numConeRes, 0);
                std::vector<double> activeResFlow(numConeRes, 0.0);
                std::unordered_set<uint32_t> activeRecSet;
                for (size_t c = 0; c < numConeRes; ++c) {
                    if (demandByCone[c] > 0.0) {
                        activeRes[c] = 1;
                        activeResFlow[c] += demandByCone[c] / resScale[c];
                    }
                    if (c < coProductFloorScaled.size() && coProductFloorScaled[c] > 0.0) {
                        activeRes[c] = 1;
                        activeResFlow[c] += coProductFloorScaled[c];
                    }
                    if (incU[c] > kScaledZeroEps) {
                        activeRes[c] = 1;
                        activeResFlow[c] += incU[c];
                    }
                }
                for (size_t k = 0; k < numCands; ++k) {
                    if (incX[k] > 0.0) {
                        isIncActive[k] = 1;
                        addToSubset(k);
                        activeRecSet.insert(candidates[k].recipe_idx);
                        for (size_t inC : candInSlots[k]) {
                            activeRes[inC] = 1;
                            activeResFlow[inC] += incX[k];
                        }
                        for (size_t outC : candOutSlots[k]) {
                            activeRes[outC] = 1;
                            activeResFlow[outC] += incX[k];
                        }
                    }
                }

                // Effective cap always accommodates the incumbent core
                const size_t effectiveCap = std::max(maxBinaries, subsetCount);

                // 2. Include best alternative machine for incumbent-active recipes
                for (uint32_t rIdx : activeRecSet) {
                    if (subsetCount >= effectiveCap) break;
                    auto it = candsByRecipe.find(rIdx);
                    if (it == candsByRecipe.end()) continue;
                    for (size_t k : it->second) {
                        if (subsetCount >= effectiveCap) break;
                        if (candBestPerRecipe[k] && !subset[k]) {
                            addToSubset(k);
                        }
                    }
                }

                // 3. Include 1 disposal sink per active resource with excess or multi-output origin
                for (size_t c = 0; c < numConeRes && subsetCount < effectiveCap; ++c) {
                    if (!activeRes[c] || survDisposalsByCone[c].empty()) continue;
                    if (incS[c] <= kScaledZeroEps && !isExcessForbiddenForRes(coneResources[c])) {
                        continue;
                    }
                    size_t bestSink = survDisposalsByCone[c].front();
                    for (size_t sk : survDisposalsByCone[c]) {
                        if (candMachFactor[sk] < candMachFactor[bestSink]) bestSink = sk;
                    }
                    addToSubset(bestSink);
                }

                // 4. Score candidate alternatives around activeRes (direct neighborhood + top-K multi-step)
                struct ScoredAlt {
                    size_t k = 0;
                    uint8_t orphan = 0;
                    uint8_t rcBucket = 0;
                    uint16_t missingIns = 0;
                    uint16_t coveredOuts = 0;
                    uint16_t complexity = 0;
                    double complexityWeight = 1.0;
                    double rcNorm = 0.0;
                    double machFactor = 0.0;
                };
                auto scoreCand = [&](size_t k) -> ScoredAlt {
                    ScoredAlt sa;
                    sa.k = k;
                    sa.orphan = candHasOrphanIn[k];
                    sa.rcNorm = candRcNorm[k];
                    sa.complexityWeight = candidates[k].complexity_weight;
                    if (sa.rcNorm <= 1e-6) sa.rcBucket = 0;
                    else if (sa.rcNorm <= 0.35) sa.rcBucket = 1;
                    else if (sa.rcNorm <= 1.05) sa.rcBucket = 2;
                    else sa.rcBucket = 3;

                    uint16_t miss = 0;
                    for (size_t inC : candInSlots[k]) {
                        if (!activeRes[inC] && !extSupplyPossible[inC]) ++miss;
                    }
                    uint16_t covOut = 0;
                    uint16_t newOut = 0;
                    for (size_t outC : candOutSlots[k]) {
                        if (activeRes[outC]) ++covOut;
                        else ++newOut;
                    }
                    sa.missingIns = miss;
                    sa.coveredOuts = covOut;
                    sa.complexity = static_cast<uint16_t>(
                        std::min<size_t>(65000, candInSlots[k].size() + newOut));
                    sa.machFactor = candMachFactor[k];
                    return sa;
                };
                auto altCmp = [](const ScoredAlt& a, const ScoredAlt& b) {
                    if (a.orphan != b.orphan) return a.orphan < b.orphan;
                    if (a.missingIns != b.missingIns) return a.missingIns < b.missingIns;
                    if (a.rcBucket != b.rcBucket) return a.rcBucket < b.rcBucket;
                    if (a.coveredOuts != b.coveredOuts) return a.coveredOuts > b.coveredOuts;
                    if (a.complexity != b.complexity) return a.complexity < b.complexity;
                    if (std::abs(a.rcNorm - b.rcNorm) > 1e-6) return a.rcNorm < b.rcNorm;
                    if (std::abs(a.complexityWeight - b.complexityWeight) >
                        1e-6 * std::max(1.0, std::max(a.complexityWeight, b.complexityWeight))) {
                        return a.complexityWeight < b.complexityWeight;
                    }
                    if (std::abs(a.machFactor - b.machFactor) > 1e-9) return a.machFactor < b.machFactor;
                    return a.k < b.k;
                };

                // Order active resources: targets first, then highest-flow internal resources
                std::vector<size_t> orderedActiveRes;
                orderedActiveRes.reserve(numConeRes);
                for (size_t c = 0; c < numConeRes; ++c) {
                    if (activeRes[c]) orderedActiveRes.push_back(c);
                }
                std::sort(orderedActiveRes.begin(), orderedActiveRes.end(), [&](size_t a, size_t b) {
                    const bool ta = demandByCone[a] > 0.0;
                    const bool tb = demandByCone[b] > 0.0;
                    if (ta != tb) return ta > tb;
                    if (std::abs(activeResFlow[a] - activeResFlow[b]) > 1e-9) {
                        return activeResFlow[a] > activeResFlow[b];
                    }
                    return a < b;
                });

                std::vector<ScoredAlt> directAlts;
                std::vector<ScoredAlt> multiStepAlts;
                std::vector<uint8_t> queuedAlt(numCands, 0);
                std::vector<ScoredAlt> localDirect;
                std::vector<ScoredAlt> localMulti;

                for (size_t c : orderedActiveRes) {
                    localDirect.clear();
                    localMulti.clear();
                    for (size_t k : survProducersByCone[c]) {
                        if (subset[k] || queuedAlt[k]) continue;
                        const ScoredAlt sa = scoreCand(k);
                        if (sa.missingIns == 0) {
                            localDirect.push_back(sa);
                        } else if (sa.rcNorm <= 1.05 || isDiscretePrimary) {
                            localMulti.push_back(sa);
                        }
                    }
                    if (localDirect.size() > topKDirect) {
                        std::partial_sort(localDirect.begin(), localDirect.begin() + topKDirect,
                                          localDirect.end(), altCmp);
                        localDirect.resize(topKDirect);
                    } else {
                        std::sort(localDirect.begin(), localDirect.end(), altCmp);
                    }
                    for (const auto& sa : localDirect) {
                        queuedAlt[sa.k] = 1;
                        directAlts.push_back(sa);
                    }

                    if (localMulti.size() > topKMultiStep) {
                        std::partial_sort(localMulti.begin(), localMulti.begin() + topKMultiStep,
                                          localMulti.end(), altCmp);
                        localMulti.resize(topKMultiStep);
                    } else {
                        std::sort(localMulti.begin(), localMulti.end(), altCmp);
                    }
                    for (const auto& sa : localMulti) {
                        queuedAlt[sa.k] = 1;
                        multiStepAlts.push_back(sa);
                    }

                    // Byproduct recycling shortcuts for excess resources, plus 1-input adapter/
                    // uncanning shortcuts for active non-excess co-products feeding back into activeRes.
                    if (incS[c] > kScaledZeroEps) {
                        localDirect.clear();
                        for (size_t k : survConsumersByCone[c]) {
                            if (subset[k] || queuedAlt[k]) continue;
                            bool feedsBack = false;
                            for (size_t outC : candOutSlots[k]) {
                                if (activeRes[outC]) {
                                    feedsBack = true;
                                    break;
                                }
                            }
                            if (!feedsBack) continue;
                            const ScoredAlt sa = scoreCand(k);
                            if (sa.missingIns == 0) {
                                localDirect.push_back(sa);
                            }
                        }
                        if (localDirect.size() > 2) {
                            std::partial_sort(localDirect.begin(), localDirect.begin() + 2,
                                              localDirect.end(), altCmp);
                            localDirect.resize(2);
                        } else {
                            std::sort(localDirect.begin(), localDirect.end(), altCmp);
                        }
                        for (const auto& sa : localDirect) {
                            queuedAlt[sa.k] = 1;
                            directAlts.push_back(sa);
                        }
                    } else if (!index.isRateInvariant(coneResources[c])) {
                        bool foundAdapter = false;
                        ScoredAlt bestAdapter;
                        for (size_t k : survConsumersByCone[c]) {
                            if (subset[k] || queuedAlt[k]) continue;
                            if (index.m_recipeStaticInputs[candidates[k].recipe_idx].size() != 1) continue;
                            bool feedsBack = false;
                            for (size_t outC : candOutSlots[k]) {
                                if (outC != c && activeRes[outC]) {
                                    feedsBack = true;
                                    break;
                                }
                            }
                            if (!feedsBack) continue;
                            const ScoredAlt sa = scoreCand(k);
                            if (sa.missingIns == 0 && (!foundAdapter || altCmp(sa, bestAdapter))) {
                                foundAdapter = true;
                                bestAdapter = sa;
                            }
                        }
                        if (foundAdapter) {
                            queuedAlt[bestAdapter.k] = 1;
                            directAlts.push_back(bestAdapter);
                        }
                    }
                }

                std::sort(directAlts.begin(), directAlts.end(), altCmp);
                std::sort(multiStepAlts.begin(), multiStepAlts.end(), altCmp);

                // Reserve up to 25% of free binary slots for multi-step alternatives + their spines
                const size_t freeSlots = (effectiveCap > subsetCount) ? (effectiveCap - subsetCount) : 0;
                const size_t multiReserve = multiStepAlts.empty() ? 0 : std::min<size_t>(freeSlots / 4, 48);
                const size_t directLimit = effectiveCap - multiReserve;

                for (const auto& sa : directAlts) {
                    if (subsetCount >= directLimit) break;
                    addToSubset(sa.k);
                }

                // 5. Add multi-step alternatives atomically with compact shortest-path spine completion
                std::vector<uint8_t> subsetHasProducer(numConeRes, 0);
                for (size_t k = 0; k < numCands; ++k) {
                    if (!subset[k]) continue;
                    for (size_t outC : candOutSlots[k]) {
                        subsetHasProducer[outC] = 1;
                    }
                }

                for (const auto& sa : multiStepAlts) {
                    if (subsetCount >= effectiveCap) break;
                    if (subset[sa.k]) continue;

                    std::vector<size_t> chainCands;
                    std::unordered_set<size_t> chainCandSet;
                    std::unordered_set<size_t> visitedRes;
                    std::queue<std::pair<size_t, int>> q;
                    chainCands.push_back(sa.k);
                    chainCandSet.insert(sa.k);

                    constexpr int kMaxSpineDepth = 4;
                    constexpr size_t kMaxChainAdd = 6;
                    bool chainFeasible = true;

                    for (size_t inC : candInSlots[sa.k]) {
                        if (!extSupplyPossible[inC] && !subsetHasProducer[inC] && visitedRes.insert(inC).second) {
                            q.push({inC, 0});
                        }
                    }

                    while (!q.empty() && chainFeasible) {
                        const auto [needC, depth] = q.front();
                        q.pop();
                        if (depth >= kMaxSpineDepth || chainCands.size() >= kMaxChainAdd) {
                            chainFeasible = false;
                            break;
                        }
                        // Pick the best surviving producer of needC
                        bool foundProd = false;
                        ScoredAlt bestProd;
                        for (size_t pk : survProducersByCone[needC]) {
                            if (subset[pk] || chainCandSet.count(pk) > 0) {
                                foundProd = true;
                                bestProd.k = pk;
                                break;
                            }
                            const ScoredAlt psa = scoreCand(pk);
                            if (!foundProd || altCmp(psa, bestProd)) {
                                foundProd = true;
                                bestProd = psa;
                            }
                        }
                        if (!foundProd) {
                            chainFeasible = false;
                            break;
                        }
                        if (!subset[bestProd.k] && chainCandSet.insert(bestProd.k).second) {
                            chainCands.push_back(bestProd.k);
                            if (subsetCount + chainCands.size() > effectiveCap) {
                                chainFeasible = false;
                                break;
                            }
                            for (size_t inC : candInSlots[bestProd.k]) {
                                if (!extSupplyPossible[inC] && !subsetHasProducer[inC] &&
                                    visitedRes.insert(inC).second) {
                                    q.push({inC, depth + 1});
                                }
                            }
                        }
                    }

                    if (chainFeasible && subsetCount + chainCands.size() <= effectiveCap) {
                        for (size_t ck : chainCands) {
                            if (addToSubset(ck)) {
                                for (size_t outC : candOutSlots[ck]) {
                                    subsetHasProducer[outC] = 1;
                                }
                            }
                        }
                    }
                }

                // Backfill any leftover multiReserve slots with remaining direct alternatives
                for (const auto& sa : directAlts) {
                    if (subsetCount >= effectiveCap) break;
                    addToSubset(sa.k);
                }

                // 6. Co-inductive dead-end cleanup on non-incumbent candidates in subset
                std::vector<uint32_t> subProdCount(numConeRes, 0);
                std::vector<std::vector<size_t>> subConsumers(numConeRes);
                for (size_t k = 0; k < numCands; ++k) {
                    if (!subset[k]) continue;
                    for (size_t outC : candOutSlots[k]) ++subProdCount[outC];
                    for (size_t inC : candInSlots[k]) subConsumers[inC].push_back(k);
                }
                std::queue<size_t> deadResQ;
                std::vector<uint8_t> resAlive(numConeRes, 0);
                for (size_t c = 0; c < numConeRes; ++c) {
                    if (extSupplyPossible[c] || subProdCount[c] > 0) {
                        resAlive[c] = 1;
                    } else if (!subConsumers[c].empty()) {
                        deadResQ.push(c);
                    }
                }
                while (!deadResQ.empty()) {
                    const size_t deadC = deadResQ.front();
                    deadResQ.pop();
                    for (size_t k : subConsumers[deadC]) {
                        if (!subset[k] || isIncActive[k]) continue;
                        subset[k] = 0;
                        for (size_t outC : candOutSlots[k]) {
                            if (subProdCount[outC] > 0 && --subProdCount[outC] == 0 &&
                                !extSupplyPossible[outC] && resAlive[outC]) {
                                resAlive[outC] = 0;
                                deadResQ.push(outC);
                            }
                        }
                    }
                }

                return subset;
            };

            // Stage 1: Fast LP-neighborhood narrowed MILP (~90-120 binaries)
            // On large cones, a 1% relative MIP gap is smaller than a single node on multi-node
            // factories (lambda = 4.0) while preventing SCIP from spending > 1 s proving tiny
            // fractional machine tie-breakers after the optimal discrete node set is already found.
            const double twoStageGap = std::max(req.milp_relative_gap, 0.01);
            const double stage2Gap = std::max(req.milp_relative_gap, 0.005);
            const size_t lpActiveCount = static_cast<size_t>(lpActiveNodes);
            const size_t minAltSlots = (lpActiveCount >= 200)
                ? 16
                : std::clamp<size_t>(lpActiveCount / 8 + 16, 16, 48);
            const size_t rawStage1Cap = std::clamp<size_t>(lpActiveCount * 2 + 32, 96, 120);
            const size_t stage1MaxBin = std::min<size_t>(
                std::max<size_t>(360, lpActiveCount),
                std::max(rawStage1Cap, lpActiveCount + minAltSlots));
            // Always construct subset1 from the full LP support so 100% of lpSupportMask
            // (and therefore prunedSupport <= lpSupportMask) is guaranteed inside subset1,
            // while passing prunedX/prunedU/prunedS as the cleaner warm-start hint.
            const std::vector<uint8_t> subset1 = selectNarrowedMilpSubset(
                xScaledSol, uScaledSol, sScaledSol, stage1MaxBin, /*topKDirect=*/3, /*topKMultiStep=*/1);

            const int stage1BudgetMs = std::min(
                req.milp_time_limit_ms,
                std::max(350, (req.milp_time_limit_ms * 70) / 100));
            const auto remStage1Ms = [&]() -> int {
                const int elapsed = static_cast<int>(std::ceil(absl::ToDoubleMilliseconds(absl::Now() - tMilpStart)));
                return stage1BudgetMs - elapsed;
            };
            const auto needsMilpRetry = [](MPSolver::ResultStatus st) {
                return st == MPSolver::INFEASIBLE || st == MPSolver::ABNORMAL;
            };
            double prevFeasTol = initFeasTol;
            bool prevRcBounds = true;
            bool prevSafeNum = false;
            constexpr int kStage1MaxNodes = 1200;
            constexpr int kStage2MaxNodes = 800;
            MilpSolveOutcome out1 = solveMilpSubset(
                subset1, prunedX, prunedU, prunedS,
                stage1BudgetMs, MilpModelSize::Narrowed, twoStageGap,
                prevRcBounds, prevFeasTol, prevSafeNum, kStage1MaxNodes);
            if (needsMilpRetry(out1.status) && !isCancelled(cancelFlag) && remStage1Ms() >= 100) {
                const bool safeNum = (out1.status == MPSolver::ABNORMAL);
                prevRcBounds = false;
                prevSafeNum = safeNum;
                out1 = solveMilpSubset(
                    subset1, prunedX, prunedU, prunedS,
                    remStage1Ms(), MilpModelSize::Narrowed, twoStageGap,
                    prevRcBounds, prevFeasTol, prevSafeNum, kStage1MaxNodes);
            }
            if (needsMilpRetry(out1.status) && !isCancelled(cancelFlag) && remStage1Ms() >= 100 &&
                (1e-6 > prevFeasTol || !prevSafeNum)) {
                prevFeasTol = std::max(prevFeasTol, 1e-6);
                prevRcBounds = false;
                prevSafeNum = true;
                out1 = solveMilpSubset(
                    subset1, prunedX, prunedU, prunedS,
                    remStage1Ms(), MilpModelSize::Narrowed, twoStageGap,
                    prevRcBounds, prevFeasTol, prevSafeNum, kStage1MaxNodes);
            }
            if (needsMilpRetry(out1.status) && !isCancelled(cancelFlag) && remStage1Ms() >= 100 &&
                1e-5 > prevFeasTol) {
                prevFeasTol = 1e-5;
                prevRcBounds = false;
                prevSafeNum = true;
                out1 = solveMilpSubset(
                    subset1, prunedX, prunedU, prunedS,
                    remStage1Ms(), MilpModelSize::Narrowed, twoStageGap,
                    prevRcBounds, prevFeasTol, prevSafeNum, kStage1MaxNodes);
            }
            if (out1.status == MPSolver::NOT_SOLVED && !isCancelled(cancelFlag)) {
                const int elapsed = static_cast<int>(std::ceil(absl::ToDoubleMilliseconds(absl::Now() - tMilpStart)));
                const int remTotalMs = req.milp_time_limit_ms - elapsed;
                if (remTotalMs >= 150) {
                    prevRcBounds = false;
                    prevFeasTol = std::max(initFeasTol, 1e-6);
                    prevSafeNum = true;
                    out1 = solveMilpSubset(
                        subset1, prunedX, prunedU, prunedS,
                        remTotalMs, MilpModelSize::Narrowed, twoStageGap,
                        prevRcBounds, prevFeasTol, prevSafeNum, kStage1MaxNodes);
                }
            }
            const double stage1Ms = absl::ToDoubleMilliseconds(absl::Now() - tMilpStart);
            bestOut = std::move(out1);

            // Stage 2: Incumbent-centered neighborhood refinement when Stage 1 changed the active
            // support and finished quickly enough to stay interactive (or tightened after a Stage 1 limit)
            if ((bestOut.status == MPSolver::OPTIMAL || bestOut.status == MPSolver::FEASIBLE) &&
                !isCancelled(cancelFlag)) {
                const bool supportChanged = (bestOut.active_support != lpSupportMask);
                const int remMs = req.milp_time_limit_ms - static_cast<int>(std::ceil(stage1Ms));
                const bool worthStage2 =
                    supportChanged && remMs >= 150 &&
                    (bestOut.status != MPSolver::OPTIMAL || stage1Ms < 350.0);
                if (worthStage2) {
                    size_t s1ActiveCount = 0;
                    for (uint8_t a : bestOut.active_support) s1ActiveCount += a;
                    const bool s1Optimal = (bestOut.status == MPSolver::OPTIMAL);
                    const size_t stage2Cap =
                        (req.objective == GeneratorObjectiveKind::MinimizeMachines)
                            ? 128
                            : (s1Optimal ? 140 : 120);
                    const size_t rawStage2Cap = std::clamp<size_t>(s1ActiveCount * 2 + 36, 96, stage2Cap);
                    const size_t s2MinAlt = (s1ActiveCount >= 200)
                        ? 16
                        : std::clamp<size_t>(s1ActiveCount / 8 + 16, 16, 48);
                    const size_t stage2MaxBin = std::min<size_t>(
                        std::max<size_t>(360, s1ActiveCount),
                        std::max(rawStage2Cap, s1ActiveCount + s2MinAlt));
                    const std::vector<uint8_t> subset2 = selectNarrowedMilpSubset(
                        bestOut.x_scaled, bestOut.u_scaled, bestOut.s_scaled,
                        stage2MaxBin,
                        /*topKDirect=*/s1Optimal ? 4 : 3,
                        /*topKMultiStep=*/s1Optimal ? 2 : 1);
                    size_t newBinaries = 0;
                    for (size_t k = 0; k < numCands; ++k) {
                        if (subset2[k] && !subset1[k]) ++newBinaries;
                    }
                    if (newBinaries > 0) {
                        const int stage2BudgetMs = s1Optimal
                            ? std::min(remMs, std::max(200, req.milp_time_limit_ms / 3))
                            : remMs;
                        const double effStage2Gap = s1Optimal ? stage2Gap : twoStageGap;
                        MilpSolveOutcome out2 = solveMilpSubset(
                            subset2, bestOut.x_scaled, bestOut.u_scaled, bestOut.s_scaled,
                            stage2BudgetMs, MilpModelSize::Narrowed, effStage2Gap,
                            prevRcBounds, prevFeasTol, prevSafeNum, kStage2MaxNodes);
                        if (out2.status == MPSolver::OPTIMAL || out2.status == MPSolver::FEASIBLE) {
                            const double budgetLimit =
                                (primaryLockVal + primaryBudgetDelta) * (1.0 + 1e-3) + 1e-6;
                            const bool out2BudgetOk = !useRelaxedBudget ||
                                (relPrimaryCost.evaluate(out2.x_scaled, out2.u_scaled, out2.s_scaled) <= budgetLimit);
                            if (out2BudgetOk &&
                                (out2.obj_value < bestOut.obj_value - 1e-6 ||
                                 (out2.status == MPSolver::OPTIMAL && bestOut.status != MPSolver::OPTIMAL &&
                                  out2.obj_value <= bestOut.obj_value + 1e-6))) {
                                stage1BackupOut = std::move(bestOut);
                                bestOut = std::move(out2);
                            }
                        }
                    }
                }
            }

            VLOG(1) << "ProductionGenerator: two-stage MILP pruned " << preSurvivingCount
                    << " -> " << bestOut.binary_count << " binaries (stage1=" << stage1Ms << "ms, total="
                    << absl::ToDoubleMilliseconds(absl::Now() - tMilpStart) << "ms, status="
                    << static_cast<int>(bestOut.status) << ")";
        }

        result.stats.milp_solver_name = bestOut.backend_name;
        result.stats.milp_surviving_candidates = bestOut.binary_count;

        if (!bestOut.backend_available) {
            result.stats.milp_status = GeneratorMilpStatus::FallbackToLp;
            LOG(WARNING) << "ProductionGenerator: No OR-Tools MIP backend available; falling back to LP.";
        } else if (bestOut.status == MPSolver::OPTIMAL || bestOut.status == MPSolver::FEASIBLE) {
            result.stats.milp_status = (bestOut.status == MPSolver::OPTIMAL)
                ? GeneratorMilpStatus::Optimal
                : GeneratorMilpStatus::FeasibleTimeLimit;

            std::vector<uint8_t> activeSupport = bestOut.active_support;
            std::vector<double> builtCap = bestOut.built_cap;
            std::vector<double> xMilpScaled = bestOut.x_scaled;
            std::vector<double> uMilpScaled = bestOut.u_scaled;
            std::vector<double> sMilpScaled = bestOut.s_scaled;

            // Post-MILP Subtree-Aware Parallel Duplicate Collapse Pass (single reusable GLOP solver):
            // If MIP gap or time-limit termination left redundant parallel candidates or exclusive
            // multi-node upstream side-chains, greedily drop them whenever feasibility and objective improve.
            {
                const bool useIntBuiltPost =
                    (req.objective == GeneratorObjectiveKind::MinimizeMachines) &&
                    (bestOut.binary_count <= 128);
                runFastSupportPruner(
                    activeSupport, builtCap, xMilpScaled, uMilpScaled, sMilpScaled,
                    useIntBuiltPost, /*maxTrials=*/48, /*timeBudgetMs=*/250.0,
                    maxAllowedPruneRelRes);
            }

            // Post-MILP Continuous GLOP Polish Pass on fixed discrete support (y*=1, and M_k <= N_k* when integer N_k used).
            // Never overwrite the verified mass-balanced Stage 1/2/3 LP solution with an unpolished
            // SCIP vector if dropping SCIP Big-M trickle binaries (my[k]=0, mx[k]>0) makes exact GLOP
            // infeasible; first retry polish including trickle_support, and if still infeasible fall
            // back cleanly to the verified continuous LP solution.
            bool polishSolvedAny = false;
            int lastPolishGlopStatus = -1;
            auto runPolishOnSupport = [&](const std::vector<uint8_t>& supp,
                                          const std::vector<double>& caps,
                                          bool enforcePrimaryBudget,
                                          std::vector<double>& outX,
                                          std::vector<double>& outU,
                                          std::vector<double>& outS) -> bool {
                auto polish = createGlopSolver("ProductionGeneratorPolish");
                std::vector<MPVariable*> px(numCands, nullptr);
                for (size_t k = 0; k < numCands; ++k) {
                    if (!supp[k]) continue;
                    const double mf = std::max(1e-12, candMachFactor[k]);
                    const double ub = std::isfinite(caps[k])
                        ? std::max(xMilpScaled[k] * (1.0 + 1e-5), (caps[k] + 1e-4) / mf)
                        : kInf;
                    px[k] = polish->MakeNumVar(0.0, ub, "px_" + std::to_string(k));
                }
                std::vector<MPVariable*> pu(numConeRes, nullptr);
                std::vector<MPVariable*> ps(numConeRes, nullptr);
                for (size_t c = 0; c < numConeRes; ++c) {
                    const uint32_t resIdx = coneResources[c];
                    if (hasExternalVar[c]) {
                        const double ub = (orphanGuardActive && c < orphanZeroLocked.size() && orphanZeroLocked[c])
                            ? 0.0
                            : (inputUnlimited[resIdx] ? kInf : (inputCap[resIdx] / resScale[c]));
                        pu[c] = polish->MakeNumVar(0.0, ub, "pu_" + std::to_string(c));
                    }
                    const auto [psLb, psUb] = sBoundsForSlot(c, /*enforceCoProdFloor=*/true);
                    ps[c] = polish->MakeNumVar(psLb, psUb, "ps_" + std::to_string(c));
                }
                for (size_t c = 0; c < numConeRes; ++c) {
                    const double rhs = demandByCone[c] / resScale[c];
                    MPConstraint* row = polish->MakeRowConstraint(rhs, rhs);
                    if (pu[c] != nullptr) row->SetCoefficient(pu[c], 1.0);
                    for (const auto& [k, coeff] : rowNetTerms[c]) {
                        if (px[k] != nullptr) row->SetCoefficient(px[k], coeff);
                    }
                    row->SetCoefficient(ps[c], -1.0);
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
                    MPConstraint* capRow = polish->MakeRowConstraint(-kInf, rhs);
                    if (pu[c] != nullptr) capRow->SetCoefficient(pu[c], invScale);
                    for (size_t k : extractorsByCone[c]) {
                        if (px[k] == nullptr) continue;
                        auto it = candidates[k].out_amounts.find(resIdx);
                        if (it != candidates[k].out_amounts.end() && it->second > kZeroEps) {
                            capRow->SetCoefficient(px[k], ((it->second * candScale[k]) / resScale[c]) * invScale);
                        }
                    }
                }
                const double polishPrimaryLockBase = std::max(primaryLockVal, preLockStage1Primary);
                if (isStrictByproductStage1) {
                    addLinearUpperBoundRow(*polish, costByp, px, pu, ps, stage1Obj + strictBypTol);
                }
                if (useRelaxedBudget && enforcePrimaryBudget) {
                    addLinearUpperBoundRow(*polish, relPrimaryCost, px, pu, ps,
                                           polishPrimaryLockBase + primaryBudgetDelta);
                }
                if (lockStage2ByproductsAtZeroTau) {
                    addLinearUpperBoundRow(*polish, costByp, px, pu, ps, unguardedStage2BypVal + stage2BypTol);
                }

                // Regime B top-off: maximize harvested co-products on the active support so
                // byproduct=allow never spills the 1e-6 MILP feasibility cushion into excess.
                if (fixedTargetCount == 0 && hasCoProductTargets) {
                    LinearCost coProdMaxCost;
                    coProdMaxCost.x.assign(numCands, 0.0);
                    coProdMaxCost.u.assign(numConeRes, 0.0);
                    coProdMaxCost.s.assign(numConeRes, 0.0);
                    bool anyCoProd = false;
                    for (size_t c = 0; c < numConeRes; ++c) {
                        const uint32_t resIdx = coneResources[c];
                        if (isCoProductTargetRes[resIdx] && ps[c] != nullptr) {
                            coProdMaxCost.s[c] = -resourceNormWeight(resIdx) * resScale[c];
                            anyCoProd = true;
                        }
                    }
                    if (anyCoProd) {
                        const LpTerms cpTerms = bindLinearCost(coProdMaxCost, px, pu, ps);
                        double cpObj = 0.0;
                        if (!cpTerms.empty() &&
                            solveMinimizeStage(*polish, cpTerms, cpObj, nullptr,
                                               /*allowFeasTolRelaxOnInfeasible=*/true) == MPSolver::OPTIMAL) {
                            for (size_t c = 0; c < numConeRes; ++c) {
                                const uint32_t resIdx = coneResources[c];
                                if (!isCoProductTargetRes[resIdx] || ps[c] == nullptr) continue;
                                const double svPol = ps[c]->solution_value();
                                if (std::isfinite(svPol) && svPol > kScaledZeroEps) {
                                    ps[c]->SetLB(std::min(ps[c]->ub(), svPol * (1.0 - 1e-11)));
                                }
                            }
                        }
                    }
                }

                // Lexicographic polish stages: exact primary (or Regime A harvest objective) ->
                // byproducts -> fractional parsimony
                LinearCost harvestPolishCost;
                std::vector<const LinearCost*> polishStages;
                if (useRelaxedBudget) {
                    if (hasCoProductCredits && coProductHarvestLocked && !isStrictByproductStage1) {
                        harvestPolishCost = relPrimaryCost;
                        for (size_t c = 0; c < numConeRes && c < coProductGamma.size(); ++c) {
                            if (coProductGamma[c] > 0.0 && ps[c] != nullptr) {
                                harvestPolishCost.s[c] -= coProductGamma[c] * resScale[c];
                            }
                        }
                        polishStages.push_back(&harvestPolishCost);
                    } else {
                        polishStages.push_back(&relPrimaryCost);
                    }
                    if (req.byproduct_policy == GeneratorByproductPolicy::AllowWithPenalty &&
                        req.objective != GeneratorObjectiveKind::MinimizeByproducts &&
                        !customIncludesByproducts) {
                        polishStages.push_back(&costByp);
                    }
                    polishStages.push_back(&costPars);
                } else {
                    polishStages.push_back(&costMach);
                    if (req.byproduct_policy == GeneratorByproductPolicy::AllowWithPenalty) {
                        polishStages.push_back(&costByp);
                    }
                    polishStages.push_back(&costPars);
                }

                auto makePolishTempUpperRow = [&](const LinearCost& lc, double ub) -> MPConstraint* {
                    double maxAbs = 0.0;
                    bool allNonNeg = true;
                    for (size_t k = 0; k < numCands; ++k) {
                        if (px[k] != nullptr && px[k]->ub() > 0.0 && std::isfinite(lc.x[k]) && lc.x[k] != 0.0) {
                            maxAbs = std::max(maxAbs, std::abs(lc.x[k]));
                            if (lc.x[k] < 0.0 || px[k]->lb() < 0.0) allNonNeg = false;
                        }
                    }
                    for (size_t c = 0; c < numConeRes; ++c) {
                        if (pu[c] != nullptr && pu[c]->ub() > 0.0 && std::isfinite(lc.u[c]) && lc.u[c] != 0.0) {
                            maxAbs = std::max(maxAbs, std::abs(lc.u[c]));
                            if (lc.u[c] < 0.0 || pu[c]->lb() < 0.0) allNonNeg = false;
                        }
                        if (ps[c] != nullptr && ps[c]->ub() > 0.0 && std::isfinite(lc.s[c]) && lc.s[c] != 0.0) {
                            maxAbs = std::max(maxAbs, std::abs(lc.s[c]));
                            if (lc.s[c] < 0.0 || ps[c]->lb() < 0.0) allNonNeg = false;
                        }
                    }
                    if (maxAbs <= 0.0 || !std::isfinite(ub)) return nullptr;
                    const double invScale = (allNonNeg && ub > 1e-12) ? (1.0 / ub) : (1.0 / maxAbs);
                    constexpr double kMinScaledCoeff = 1e-12;
                    MPConstraint* row = polish->MakeRowConstraint(-kInf, ub * invScale);
                    for (size_t k = 0; k < numCands; ++k) {
                        if (px[k] != nullptr && px[k]->ub() > 0.0 && std::isfinite(lc.x[k]) && lc.x[k] != 0.0) {
                            const double sc = lc.x[k] * invScale;
                            if (std::abs(sc) > kMinScaledCoeff) row->SetCoefficient(px[k], sc);
                        }
                    }
                    for (size_t c = 0; c < numConeRes; ++c) {
                        if (pu[c] != nullptr && pu[c]->ub() > 0.0 && std::isfinite(lc.u[c]) && lc.u[c] != 0.0) {
                            const double sc = lc.u[c] * invScale;
                            if (std::abs(sc) > kMinScaledCoeff) row->SetCoefficient(pu[c], sc);
                        }
                        if (ps[c] != nullptr && ps[c]->ub() > 0.0 && std::isfinite(lc.s[c]) && lc.s[c] != 0.0) {
                            const double sc = lc.s[c] * invScale;
                            if (std::abs(sc) > kMinScaledCoeff) row->SetCoefficient(ps[c], sc);
                        }
                    }
                    return row;
                };

                bool ok = false;
                std::vector<StageLockHandle> polLocks;
                for (size_t pi = 0; pi < polishStages.size(); ++pi) {
                    LinearCost guardedPolishBypCost;
                    const LinearCost* stageCost = polishStages[pi];
                    std::vector<MPConstraint*> tempPolGuards;
                    if (pi > 0 && stageCost == &costByp && applyAllowWithPenaltyStage2Guard) {
                        const double polM = costMach.evaluate(outX, outU, outS);
                        const double polP = costPower.empty() ? 0.0 : costPower.evaluate(outX, outU, outS);
                        const double polByp = costByp.evaluate(outX, outU, outS);
                        if (polByp > 1e-12) {
                            guardedPolishBypCost = costByp;
                            const double maxGuardTerm = 1e3 * std::max(1.0, polByp);
                            const double wMachGuard = 0.05 * polByp / std::max(1.0, polM);
                            for (size_t k = 0; k < numCands; ++k) {
                                if (candidates[k].is_disposal) continue;
                                if (costMach.x[k] > 0.0 && std::isfinite(costMach.x[k])) {
                                    guardedPolishBypCost.x[k] += std::min(costMach.x[k] * wMachGuard, maxGuardTerm);
                                }
                            }
                            if (!costPower.empty() && polP > 1e-12) {
                                const double wPwrGuard = 0.05 * polByp / polP;
                                for (size_t k = 0; k < numCands; ++k) {
                                    if (candidates[k].is_disposal) continue;
                                    if (costPower.x[k] > 0.0 && std::isfinite(costPower.x[k])) {
                                        guardedPolishBypCost.x[k] += std::min(costPower.x[k] * wPwrGuard, maxGuardTerm);
                                    }
                                }
                            }
                            stageCost = &guardedPolishBypCost;
                        }
                        if (req.objective == GeneratorObjectiveKind::MinimizeRawInputs) {
                            LinearCost nonDispMach = costMach;
                            for (size_t k = 0; k < numCands; ++k) {
                                if (candidates[k].is_disposal) nonDispMach.x[k] = 0.0;
                            }
                            if (MPConstraint* gm = makePolishTempUpperRow(nonDispMach, std::max(2.0 * polM, polM + 10.0))) {
                                tempPolGuards.push_back(gm);
                            }
                            if (!costPower.empty()) {
                                LinearCost nonDispPwr = costPower;
                                for (size_t k = 0; k < numCands; ++k) {
                                    if (candidates[k].is_disposal) nonDispPwr.x[k] = 0.0;
                                }
                                if (MPConstraint* gp = makePolishTempUpperRow(nonDispPwr, std::max(2.0 * polP, polP + 1e3))) {
                                    tempPolGuards.push_back(gp);
                                }
                            }
                        }
                    }

                    const LpTerms pTerms = bindLinearCost(*stageCost, px, pu, ps);
                    if (pTerms.empty()) {
                        for (MPConstraint* gm : tempPolGuards) {
                            gm->Clear();
                            gm->SetBounds(-kInf, kInf);
                        }
                        continue;
                    }
                    double pObj = 0.0;
                    bool pUsedRelaxed = false;
                    MPSolver::ResultStatus pst = solveMinimizeStage(
                        *polish, pTerms, pObj, nullptr, /*allowFeasTolRelaxOnInfeasible=*/true,
                        /*maxTotalMs=*/0, /*forceFreshBasis=*/false, &pUsedRelaxed);
                    if ((pst == MPSolver::ABNORMAL || pst == MPSolver::INFEASIBLE ||
                         pst == MPSolver::FEASIBLE || pst == MPSolver::NOT_SOLVED) && !polLocks.empty()) {
                        for (auto& lk : polLocks) lk.relax(1e-5, 1e-9);
                        pst = solveMinimizeStage(
                            *polish, pTerms, pObj, nullptr, /*allowFeasTolRelaxOnInfeasible=*/true,
                            /*maxTotalMs=*/0, /*forceFreshBasis=*/false, &pUsedRelaxed);
                    }
                    if (pst == MPSolver::OPTIMAL) {
                        ok = true;
                        polishSolvedAny = true;
                        for (size_t k = 0; k < numCands; ++k) outX[k] = cleanScaledVal(px[k]);
                        for (size_t c = 0; c < numConeRes; ++c) {
                            outU[c] = cleanScaledVal(pu[c]);
                            outS[c] = cleanScaledVal(ps[c]);
                        }
                        if (pi + 1 < polishStages.size()) {
                            std::vector<MPVariable*> pZeroVars;
                            if (!pUsedRelaxed) {
                                pZeroVars = collectZeroVariablesByReducedCost(
                                    px, pu, ps, std::max(1.0, std::abs(polish->Objective().Value())));
                            }
                            StageLockHandle pLock = lockMinimizeStage(*polish, pTerms, pObj);
                            pLock.fixed_zero_vars = applyZeroVariableFixes(pZeroVars);
                            polLocks.push_back(std::move(pLock));
                        }
                    } else {
                        lastPolishGlopStatus = static_cast<int>(pst);
                        for (MPConstraint* gm : tempPolGuards) {
                            gm->Clear();
                            gm->SetBounds(-kInf, kInf);
                        }
                        break;
                    }
                    for (MPConstraint* gm : tempPolGuards) {
                        gm->Clear();
                        gm->SetBounds(-kInf, kInf);
                    }
                }
                return ok;
            };

            std::vector<double> xPolScaled(numCands, 0.0);
            std::vector<double> uPolScaled(numConeRes, 0.0);
            std::vector<double> sPolScaled(numConeRes, 0.0);
            bool polishOk = runPolishOnSupport(
                activeSupport, builtCap, /*enforcePrimaryBudget=*/true, xPolScaled, uPolScaled, sPolScaled);

            if (!polishOk && useRelaxedBudget) {
                // Retry without the hard budget row (which may be ~1e-6 tighter than SCIP's
                // feasibility tolerance) and verify the minimized primary objective directly.
                if (runPolishOnSupport(activeSupport, builtCap, /*enforcePrimaryBudget=*/false,
                                       xPolScaled, uPolScaled, sPolScaled)) {
                    const double polPrimary = relPrimaryCost.evaluate(xPolScaled, uPolScaled, sPolScaled);
                    const double budgetLimit =
                        (std::max(primaryLockVal, preLockStage1Primary) + primaryBudgetDelta) * (1.0 + 1e-3) + 1e-6;
                    if (polPrimary <= budgetLimit) {
                        polishOk = true;
                    }
                }
            }

            if (!polishOk) {
                // Retry exact MILP support with uncapped continuous variables in case SCIP's
                // discrete built-count upper bound differed by ~1e-6 from exact GLOP precision.
                std::vector<double> uncapped(numCands, kInf);
                polishOk = runPolishOnSupport(
                    activeSupport, uncapped, /*enforcePrimaryBudget=*/true, xPolScaled, uPolScaled, sPolScaled);
                if (!polishOk && useRelaxedBudget &&
                    runPolishOnSupport(activeSupport, uncapped, /*enforcePrimaryBudget=*/false,
                                       xPolScaled, uPolScaled, sPolScaled)) {
                    const double polPrimary = relPrimaryCost.evaluate(xPolScaled, uPolScaled, sPolScaled);
                    const double budgetLimit =
                        (std::max(primaryLockVal, preLockStage1Primary) + primaryBudgetDelta) * (1.0 + 1e-3) + 1e-6;
                    if (polPrimary <= budgetLimit) {
                        polishOk = true;
                    }
                }
            }

            if (!polishOk && bestOut.trickle_support.size() == numCands) {
                std::vector<uint8_t> mergedSupp = activeSupport;
                std::vector<double> mergedCap(numCands, kInf);
                for (size_t k = 0; k < numCands; ++k) {
                    if (bestOut.trickle_support[k]) {
                        mergedSupp[k] = 1;
                    }
                }
                polishOk = runPolishOnSupport(
                    mergedSupp, mergedCap, /*enforcePrimaryBudget=*/true, xPolScaled, uPolScaled, sPolScaled);
                if (!polishOk && useRelaxedBudget &&
                    runPolishOnSupport(mergedSupp, mergedCap, /*enforcePrimaryBudget=*/false,
                                       xPolScaled, uPolScaled, sPolScaled)) {
                    const double polPrimary = relPrimaryCost.evaluate(xPolScaled, uPolScaled, sPolScaled);
                    const double budgetLimit =
                        (std::max(primaryLockVal, preLockStage1Primary) + primaryBudgetDelta) * (1.0 + 1e-3) + 1e-6;
                    if (polPrimary <= budgetLimit) {
                        polishOk = true;
                    }
                }
            }

            if (!polishOk && stage1BackupOut.has_value()) {
                // Stage 2's neighborhood refinement passed SCIP's tolerances but failed exact GLOP
                // polish; retry polish on the Stage 1 backup incumbent before falling back to LP.
                const std::vector<double> savedMilpX = std::move(xMilpScaled);
                xMilpScaled = stage1BackupOut->x_scaled;
                polishOk = runPolishOnSupport(
                    stage1BackupOut->active_support, stage1BackupOut->built_cap,
                    /*enforcePrimaryBudget=*/true, xPolScaled, uPolScaled, sPolScaled);
                if (!polishOk && useRelaxedBudget &&
                    runPolishOnSupport(stage1BackupOut->active_support, stage1BackupOut->built_cap,
                                       /*enforcePrimaryBudget=*/false, xPolScaled, uPolScaled, sPolScaled)) {
                    const double polPrimary = relPrimaryCost.evaluate(xPolScaled, uPolScaled, sPolScaled);
                    const double budgetLimit =
                        (std::max(primaryLockVal, preLockStage1Primary) + primaryBudgetDelta) * (1.0 + 1e-3) + 1e-6;
                    if (polPrimary <= budgetLimit) {
                        polishOk = true;
                    }
                }
                if (!polishOk) {
                    xMilpScaled = savedMilpX;
                }
            }

            if (polishOk) {
                xScaledSol = std::move(xPolScaled);
                uScaledSol = std::move(uPolScaled);
                sScaledSol = std::move(sPolScaled);
            } else {
                const double dbgBudget = (primaryLockVal + primaryBudgetDelta) * (1.0 + 1e-3) + 1e-6;
                result.stats.milp_status = GeneratorMilpStatus::FallbackToLp;
                if (polishSolvedAny) {
                    const double dbgPolPrim = relPrimaryCost.evaluate(xPolScaled, uPolScaled, sPolScaled);
                    LOG(WARNING) << "ProductionGenerator: Post-MILP polish failed on MILP support "
                                    "(polPrimary=" << dbgPolPrim << " budget=" << dbgBudget
                                    << " useRelaxed=" << useRelaxedBudget
                                    << "); keeping verified mass-balanced LP solution.";
                } else {
                    LOG(WARNING) << "ProductionGenerator: Post-MILP polish GLOP failed on MILP support "
                                    "(glopStatus=" << lastPolishGlopStatus
                                    << " budget=" << dbgBudget
                                    << " useRelaxed=" << useRelaxedBudget
                                    << "); keeping verified mass-balanced LP solution.";
                }
            }
        } else {
            result.stats.milp_status = GeneratorMilpStatus::FallbackToLp;
            LOG(WARNING) << "ProductionGenerator: MILP (" << bestOut.backend_name
                         << ") returned status " << static_cast<int>(bestOut.status)
                         << "; falling back to LP solution.";
        }
        result.stats.milp_time_ms = absl::ToDoubleMilliseconds(absl::Now() - tMilpStart);
    }

    // Compute final primary objective & overhead % relative to pure LP
    const double finalPrimaryObj = isDiscretePrimary
        ? costMach.evaluate(xScaledSol, uScaledSol, sScaledSol)
        : relPrimaryCost.evaluate(xScaledSol, uScaledSol, sScaledSol);
    result.lp_primary_objective = finalPrimaryObj;
    const double primaryRefScale = std::max(1e-30, relPrimaryCost.maxAbsCoeff());
    if (!isDiscretePrimary && lpBasePrimaryObj > 1e-12 * primaryRefScale) {
        result.primary_overhead_pct =
            std::max(0.0, ((finalPrimaryObj - lpBasePrimaryObj) / lpBasePrimaryObj) * 100.0);
    }

    // Convert scaled primal values to physical rates (crafts/s and resource/s)
    xSol.assign(numCands, 0.0);
    uSol.assign(numConeRes, 0.0);
    sSol.assign(numConeRes, 0.0);
    for (size_t k = 0; k < numCands; ++k) {
        const double crafts = xScaledSol[k] * candScale[k];
        const double maxFlow = crafts * candMaxPortAmt[k];
        const double mach = crafts * candidates[k].craft_time_s;
        xSol[k] = (maxFlow <= kZeroEps && mach <= kZeroEps) ? 0.0 : crafts;
    }
    for (size_t c = 0; c < numConeRes; ++c) {
        const double uRaw = uScaledSol[c] * resScale[c];
        const double sRaw = sScaledSol[c] * resScale[c];
        uSol[c] = (uRaw <= 1e-12) ? 0.0 : uRaw;
        sSol[c] = (sRaw <= 1e-12) ? 0.0 : sRaw;
    }

    stripDustFlow(*this);
    std::vector<double> activeNetDemandByCone(numConeRes, 0.0);
    std::vector<double> activeGrossFlowByCone(numConeRes, 0.0);
    for (size_t c = 0; c < numConeRes; ++c) {
        activeNetDemandByCone[c] = demandByCone[c];
        activeGrossFlowByCone[c] = demandByCone[c];
    }
    for (size_t k = 0; k < numCands; ++k) {
        if (xSol[k] <= 0.0) continue;
        for (const auto& [resIdx, amt] : candidates[k].in_amounts) {
            const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
            activeNetDemandByCone[c] += amt * xSol[k];
            activeGrossFlowByCone[c] += amt * xSol[k];
        }
        for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
            const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
            activeNetDemandByCone[c] -= amt * xSol[k];
            activeGrossFlowByCone[c] += amt * xSol[k];
        }
    }
    for (size_t c = 0; c < numConeRes; ++c) {
        const double dustTol = 1e-7 * std::max(1e-12, activeGrossFlowByCone[c]);
        if (uSol[c] <= 1e-12 ||
            (uSol[c] <= dustTol && activeNetDemandByCone[c] <= dustTol) ||
            (activeNetDemandByCone[c] <= 1e-12 && uSol[c] / resScale[c] <= 1e-7)) {
            uSol[c] = 0.0;
        }
        if (sSol[c] <= 1e-12 || sSol[c] <= dustTol ||
            (activeGrossFlowByCone[c] <= 1e-12 && sSol[c] / resScale[c] <= 1e-7)) {
            sSol[c] = 0.0;
        }
    }

    if (isCancelled(cancelFlag)) {
        result.status = GeneratorStatus::Cancelled;
        finalizeTiming();
        return false;
    }

    return true;
}

void GenerateContext::runStage3cRightSizingAndCleanups() {
    const size_t numCands = candidates.size();
    const size_t numConeRes = coneResources.size();
    const double kInf = MPSolver::infinity();

    // ------------------------------------------------------------------------
    // 3c. Post-Polish Proportional-Stoichiometry Machine Right-Sizing (< 1 machine)
    // ------------------------------------------------------------------------
    // When an active recipe requires < 1 built machine (e.g. 0.002 Mega Chemical Reactor),
    // prefer a smaller/slower proportional-stoichiometry machine for the exact same recipe
    // that still fits inside 1 built machine (<= 1.0) with effective utilization closest to 1.0
    // (e.g. 0.62 Large Chemical Reactor or 0.55 Electric Chemical Reactor).
    // Mass balance, inputs, outputs, and integer built machine count (1) are strictly invariant.
    // Skipped for explicit MinimizeMachines (and CustomWeighted with machine_weight > 0) so
    // users explicitly minimizing effective machine count still get the fastest machine.
    const std::string rightSizeMetricId =
        !req.objective_metric_id.empty()
            ? req.objective_metric_id
            : (balancedPowerMetricId.has_value() ? *balancedPowerMetricId : std::string{});
    const bool allowMachineRightSizing =
        (req.objective != GeneratorObjectiveKind::MinimizeMachines) &&
        !(req.objective == GeneratorObjectiveKind::CustomWeighted && req.weights.machine_weight > 0.0);
    const bool enforceMetricCap =
        (!rightSizeMetricId.empty() || !costPower.empty()) &&
        (req.objective == GeneratorObjectiveKind::Balanced ||
         req.objective == GeneratorObjectiveKind::MinimizeMetric ||
         (req.objective == GeneratorObjectiveKind::CustomWeighted && req.weights.metric_weight > 0.0));

    if (allowMachineRightSizing) {
        auto buildRightSizeCandidate = [&](uint32_t rIdx,
                                           uint32_t mIdx,
                                           const std::string& machId,
                                           const std::unordered_map<std::string, gamedata::ParamValue>& params,
                                           const gamedata::NodeEval& eval,
                                           bool isPreferred,
                                           bool isAlt,
                                           EvaluatedCandidate& outCand) -> bool {
            if (eval.status == gamedata::EvalStatus::BLOCKED ||
                eval.status == gamedata::EvalStatus::ERROR ||
                !std::isfinite(eval.craft_time_s) ||
                eval.craft_time_s <= kZeroEps) {
                return false;
            }
            outCand = EvaluatedCandidate{};
            outCand.recipe_idx = rIdx;
            outCand.machine_idx = mIdx;
            outCand.machine_id = machId;
            outCand.params = eval.resolved_params;
            outCand.params_materialized = true;
            for (const auto& [pk, pv] : params) {
                if (outCand.params.find(pk) == outCand.params.end()) {
                    outCand.params[pk] = pv;
                }
            }
            outCand.craft_time_s = eval.craft_time_s;
            outCand.is_preferred_machine = isPreferred;
            outCand.is_alternate = isAlt;
            outCand.complexity_weight = pkg->effectiveMachineComplexityWeight(pkg->machines[mIdx]);

            bool hasActiveStaticIn = false;
            bool hasActiveAnyIn = false;
            bool hasActiveNonEnergyExtraIn = false;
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
                outCand.ports.push_back(EvaluatedCandidate::PortEntry{
                    ep.slot_key, resIdx, isInput, ep.amount_per_craft
                });
                if (isInput) {
                    outCand.in_amounts[resIdx] += ep.amount_per_craft;
                    hasActiveAnyIn = true;
                    if (ep.slot_key.rfind("xin:", 0) != 0) {
                        hasActiveStaticIn = true;
                    } else if (!index.isRateInvariant(resIdx)) {
                        hasActiveNonEnergyExtraIn = true;
                    }
                } else {
                    outCand.out_amounts[resIdx] += ep.amount_per_craft;
                    hasActiveAnyOut = true;
                    if (!index.isRateInvariant(resIdx)) {
                        hasActiveNonEnergyOut = true;
                    }
                }
            }
            if (outCand.ports.empty()) return false;
            outCand.is_extractor = (!hasActiveStaticIn && !hasActiveNonEnergyExtraIn && hasActiveNonEnergyOut);
            outCand.is_disposal = (hasActiveAnyIn && !hasActiveAnyOut);
            if (outCand.is_extractor && !req.include_extractor_nodes) return false;
            if (outCand.is_disposal && !req.allow_disposal_sinks) return false;

            for (const auto& mc : eval.metric_coeffs) {
                if (!mc.enabled) continue;
                auto gmit = pkg->metric_index.find(mc.metric_id);
                if (gmit == pkg->metric_index.end()) continue;
                const uint32_t mIdx = static_cast<uint32_t>(gmit->second);
                if (mc.form == gamedata::MetricFormKind::PerMachine && std::isfinite(mc.coeff)) {
                    outCand.metric_per_craft[mIdx] = mc.coeff * outCand.craft_time_s;
                } else if (mc.form == gamedata::MetricFormKind::PerCraft && std::isfinite(mc.coeff)) {
                    outCand.metric_per_craft[mIdx] = mc.coeff;
                }
            }
            return true;
        };

        // Track rate_invariant resources (e.g. EU, power) already supplied in the active factory
        // so bounded downsizing of 0-energy tiny machines (e.g. 2e-8 fluid-tank -> 4e-7 electric-canner)
        // never introduces an unsupplied energy resource.
        std::vector<uint8_t> activeRateInvSupplied(numConeRes, 0);
        for (size_t c = 0; c < numConeRes; ++c) {
            if (index.isRateInvariant(coneResources[c]) && hasExternalVar[c]) {
                activeRateInvSupplied[c] = 1;
            }
        }
        for (size_t j = 0; j < numCands; ++j) {
            if (xSol[j] <= 0.0) continue;
            for (const auto& [resIdx, amt] : candidates[j].out_amounts) {
                if (amt <= kZeroEps || !index.isRateInvariant(resIdx)) continue;
                const int32_t slot = resToConeSlot[resIdx];
                if (slot >= 0) activeRateInvSupplied[static_cast<size_t>(slot)] = 1;
            }
        }

        // Check material-stoichiometry proportionality, permitting rate_invariant input ports
        // (e.g. GTNH eu_in in power_mode=both/resource or Mindustry power) to decrease when
        // downsizing an overclocked machine to a lower voltage tier (or increase within a bounded
        // simplicity budget in Balanced mode to resolve integer tick-truncation artifacts or
        // downsize 0-energy tiny singles using an already-supplied energy resource).
        auto checkProportionalStoich = [&](const EvaluatedCandidate& cur,
                                           const EvaluatedCandidate& alt,
                                           double curX,
                                           double& outAlpha,
                                           bool& outRateInvInChanged,
                                           std::vector<std::pair<size_t, double>>& outOmittedExcess,
                                           bool allowRateInvIncrease = false,
                                           double* outRateInvDeltaPerCraft = nullptr) -> bool {
            outRateInvInChanged = false;
            outOmittedExcess.clear();
            if (outRateInvDeltaPerCraft != nullptr) *outRateInvDeltaPerCraft = 0.0;
            if (cur.is_extractor != alt.is_extractor || cur.is_disposal != alt.is_disposal) return false;
            // Never allow alt to introduce a brand-new output port that cur does not produce.
            for (const auto& [resIdx, altAmt] : alt.out_amounts) {
                if (altAmt <= kZeroEps) continue;
                if (cur.out_amounts.find(resIdx) == cur.out_amounts.end()) {
                    return false;
                }
            }
            double alpha = -1.0;
            for (const auto& [resIdx, curAmt] : cur.out_amounts) {
                auto it = alt.out_amounts.find(resIdx);
                if (it == alt.out_amounts.end() || it->second <= kZeroEps) {
                    // Allow alt to omit a non-target, non-rate-invariant output resource iff 100%
                    // of this node's production of that resource is currently pure unused excess.
                    if (isTargetRes[resIdx] || index.isRateInvariant(resIdx)) {
                        return false;
                    }
                    const int32_t slot = resToConeSlot[resIdx];
                    if (slot < 0) return false;
                    const double prodRate = curAmt * curX;
                    if (sSol[static_cast<size_t>(slot)] < prodRate - 1e-6 * std::max(1.0, prodRate)) {
                        return false;
                    }
                    outOmittedExcess.emplace_back(static_cast<size_t>(slot), prodRate);
                    continue;
                }
                const double ratio = curAmt / it->second;
                if (!std::isfinite(ratio) || ratio <= kZeroEps) return false;
                if (alpha < 0.0) {
                    alpha = ratio;
                } else if (std::abs(it->second * alpha - curAmt) > 1e-6 * std::max(1.0, curAmt)) {
                    return false;
                }
            }
            // Every input of alt must exist in cur, except an already-supplied rate_invariant
            // energy input when allowRateInvIncrease is true (bounded by allowedPowerDelta).
            for (const auto& [resIdx, altAmt] : alt.in_amounts) {
                if (cur.in_amounts.find(resIdx) == cur.in_amounts.end()) {
                    if (!allowRateInvIncrease || !index.isRateInvariant(resIdx)) {
                        return false;
                    }
                    const int32_t slot = resToConeSlot[resIdx];
                    if (slot < 0 || !activeRateInvSupplied[static_cast<size_t>(slot)]) {
                        return false;
                    }
                    continue;
                }
                if (index.isRateInvariant(resIdx)) continue;
                const double curAmt = cur.in_amounts.at(resIdx);
                if (altAmt <= kZeroEps) return false;
                const double ratio = curAmt / altAmt;
                if (!std::isfinite(ratio) || ratio <= kZeroEps) return false;
                if (alpha < 0.0) {
                    alpha = ratio;
                } else if (std::abs(altAmt * alpha - curAmt) > 1e-6 * std::max(1.0, curAmt)) {
                    return false;
                }
            }
            if (alpha <= 0.0) return false;

            // Allow alt to eliminate an auxiliary/fuel input port that cur required (strict subset
            // of inputs, identical outputs) provided that resource is not excess-forbidden; mark
            // outRateInvInChanged so the fixed-support rebalance LP scales back its upstream supply.
            for (const auto& [resIdx, curAmt] : cur.in_amounts) {
                if (index.isRateInvariant(resIdx)) continue;
                if (alt.in_amounts.find(resIdx) == alt.in_amounts.end()) {
                    if (isExcessForbiddenForRes(resIdx)) {
                        return false;
                    }
                    outRateInvInChanged = true;
                }
            }

            double rateInvDelta = 0.0;
            for (const auto& [resIdx, curAmt] : cur.in_amounts) {
                if (!index.isRateInvariant(resIdx)) continue;
                auto altIt = alt.in_amounts.find(resIdx);
                const double altScaledAmt = (altIt != alt.in_amounts.end()) ? (altIt->second * alpha) : 0.0;
                const double diff = altScaledAmt - curAmt;
                rateInvDelta += diff;
                if (!allowRateInvIncrease && altScaledAmt > curAmt * (1.0 + 1e-6) + 1e-9) {
                    return false; // Never increase rate_invariant energy draw per craft
                }
                if (std::abs(diff) > 1e-6 * std::max(1.0, curAmt)) {
                    outRateInvInChanged = true;
                }
            }
            for (const auto& [resIdx, altAmt] : alt.in_amounts) {
                if (!index.isRateInvariant(resIdx)) continue;
                if (cur.in_amounts.find(resIdx) != cur.in_amounts.end()) continue;
                const double added = altAmt * alpha;
                rateInvDelta += added;
                if (added > 1e-9) {
                    outRateInvInChanged = true;
                }
            }
            if (outRateInvDeltaPerCraft != nullptr) *outRateInvDeltaPerCraft = rateInvDelta;
            outAlpha = alpha;
            return true;
        };

        auto rateInvInPerSec = [&](const EvaluatedCandidate& c, double craftsPerS) -> double {
            double sum = 0.0;
            for (const auto& [resIdx, amt] : c.in_amounts) {
                if (index.isRateInvariant(resIdx) && amt > 0.0 && std::isfinite(amt)) {
                    sum += amt * craftsPerS;
                }
            }
            return sum;
        };

        uint32_t rightSizeMetricIdx = UINT32_MAX;
        if (!rightSizeMetricId.empty()) {
            if (auto mit = pkg->metric_index.find(rightSizeMetricId); mit != pkg->metric_index.end()) {
                rightSizeMetricIdx = static_cast<uint32_t>(mit->second);
            }
        }
        std::vector<uint32_t> linearMetricIndicesLocal;
        linearMetricIndicesLocal.reserve(index.m_linearMetrics.size());
        for (const auto& lm : index.m_linearMetrics) {
            if (auto mit = pkg->metric_index.find(lm.metric_id); mit != pkg->metric_index.end()) {
                linearMetricIndicesLocal.push_back(static_cast<uint32_t>(mit->second));
            }
        }

        auto metricPerSec = [&](const EvaluatedCandidate& c, double craftsPerS) -> double {
            if (rightSizeMetricIdx != UINT32_MAX) {
                auto it = c.metric_per_craft.find(rightSizeMetricIdx);
                if (it != c.metric_per_craft.end() && std::isfinite(it->second)) {
                    return std::max(0.0, it->second) * craftsPerS;
                }
            }
            // Fallback for power_mode=resource where linear "power" metric is disabled
            if (req.objective == GeneratorObjectiveKind::Balanced) {
                return rateInvInPerSec(c, craftsPerS);
            }
            return 0.0;
        };

        auto totalLinearMetricPerSec = [&](const EvaluatedCandidate& c, double craftsPerS) -> double {
            double sum = 0.0;
            for (uint32_t lmIdx : linearMetricIndicesLocal) {
                auto it = c.metric_per_craft.find(lmIdx);
                if (it != c.metric_per_craft.end() && std::isfinite(it->second)) {
                    sum += std::max(0.0, it->second) * craftsPerS;
                }
            }
            if (sum <= 0.0) {
                sum = rateInvInPerSec(c, craftsPerS);
            }
            return sum;
        };

        double totalFactoryPrimaryMet = 0.0;
        if (enforceMetricCap) {
            for (size_t k = 0; k < numCands; ++k) {
                if (xSol[k] > 0.0) {
                    totalFactoryPrimaryMet += metricPerSec(candidates[k], xSol[k]);
                }
            }
        }
        // In Balanced mode, allow downsizing severely under-utilized (< 0.25) single-built
        // mega-machines/multiblocks into right-sized smaller compatible machines (e.g.
        // 0.0004 mega-reactor -> 0.02 singleblock, or 0.006 batched HV LCR -> 0.56 LV ECR) when
        // built count stays <= 1 and the power delta is small:
        //  - Moderate tiny singles (0.05..0.25): tight budget (<= 0.1% per node, <= 0.5% total).
        //  - Severe tiny singles (< 0.05 with >= 4x utilization jump and <= 1.65x node power,
        //    e.g. integer tick-truncation artifacts on heavily batched multiblocks): bounded
        //    simplicity-tolerance budget (<= 3% per node, <= min(6%, 1.2*tol) total).
        double remainingNegPowerBudget =
            (enforceMetricCap && req.objective == GeneratorObjectiveKind::Balanced)
                ? std::max(4.0, 0.005 * totalFactoryPrimaryMet)
                : 0.0;
        double remainingSevereTinyBudget =
            (enforceMetricCap && req.objective == GeneratorObjectiveKind::Balanced &&
             req.simplicity_tolerance > 1e-9)
                ? std::max(16.0, std::min(0.06, req.simplicity_tolerance * 1.2) * totalFactoryPrimaryMet)
                : 0.0;
        bool anyRateInvPowerReduced = false;
        bool anyRateInvPowerIncreased = false;
        struct RateInvSwapBackup {
            size_t k = 0;
            EvaluatedCandidate prev_cand;
            double prev_x = 0.0;
        };
        std::vector<RateInvSwapBackup> rateInvIncBackups;

        // Index existing Stage D candidates by (recipe_idx, machine_idx) so Stage 3c skips
        // redundant evaluateNode() calls for enum tiers already evaluated in Stage D.
        std::unordered_map<uint64_t, std::vector<size_t>> candsByRecMach;
        candsByRecMach.reserve(numCands);
        for (size_t ci = 0; ci < numCands; ++ci) {
            const uint64_t key =
                (static_cast<uint64_t>(candidates[ci].recipe_idx) << 32) |
                static_cast<uint64_t>(candidates[ci].machine_idx);
            candsByRecMach[key].push_back(ci);
        }

        for (size_t k = 0; k < numCands; ++k) {
            if (xSol[k] <= 0.0) continue;
            materializeCandidateParams(*pkg, candidates[k]);
            const EvaluatedCandidate& cur = candidates[k];
            const double curMach = xSol[k] * cur.craft_time_s;
            if (!std::isfinite(curMach) || curMach <= 0.0) continue;
            const double curBuilt = std::max(1.0, std::ceil(std::max(0.0, curMach - 1e-6)));
            // When not metric/power-sensitive, only right-size single under-utilized machines (< 1 built);
            // when power/metric-sensitive, also check multi-machine nodes for same-or-fewer built machines
            // at strictly lower power (e.g. 1.33 EV EBF -> 1.95 HV EBF: both 2 built, 4x lower EU/t).
            if (!enforceMetricCap && curMach >= 1.0 - 1e-6) continue;
            if (curBuilt - curMach <= 1e-6 && !enforceMetricCap) continue;

            const gamedata::Recipe& rec = pkg->recipes[cur.recipe_idx];

            std::vector<std::string> compatMachines;
            compatMachines.reserve(rec.compatible_machine_ids.size());
            for (const std::string& mid : rec.compatible_machine_ids) {
                if (!gamedata::isMachineVisibleForRecipe(*pkg, index.m_visibility, globals, mid, rec.id)) {
                    continue;
                }
                auto mit = pkg->machine_index.find(mid);
                if (mit == pkg->machine_index.end() || blacklistedMachines[mit->second]) {
                    continue;
                }
                compatMachines.push_back(mid);
            }

            const gamedata::Profile* curProf = pkg->findProfile(pkg->machines[cur.machine_idx].profile);
            const bool curHasAutoEnum =
                (curProf != nullptr && profAutoEnumParams.find(curProf->id) != profAutoEnumParams.end());
            bool curHasSecondaryEnum = false;
            if (curBuilt <= 1.0 + 1e-6 && curMach < 0.25 && curProf != nullptr) {
                for (const std::string& pid : curProf->params) {
                    if (req.default_param_overrides.count(pid) > 0) continue;
                    const gamedata::ParameterDef* pdef = pkg->findParameter(pid);
                    if (pdef == nullptr || pdef->type != gamedata::ParameterType::Enum ||
                        pdef->option_set.empty()) {
                        continue;
                    }
                    const gamedata::OptionSet* oset = pkg->findOptionSet(pdef->option_set);
                    if (oset != nullptr && oset->options.size() > 1) {
                        curHasSecondaryEnum = true;
                        break;
                    }
                }
            }
            if (compatMachines.size() <= 1 && !curHasAutoEnum && !curHasSecondaryEnum) continue;

            bool pinToCurMachine = false;
            if (req.preferred_machines_only && !preferredMachineRank.empty()) {
                for (const std::string& mid : compatMachines) {
                    if (preferredMachineRank.count(mid) > 0) {
                        pinToCurMachine = true;
                        break;
                    }
                }
                if (pinToCurMachine && !curHasAutoEnum) continue;
            }

            const double curMetPerS = enforceMetricCap ? metricPerSec(cur, xSol[k]) : 0.0;
            double bestBuilt = curBuilt;
            double bestMach = curMach;
            double bestPrimaryMet = curMetPerS;
            double bestLinearMet = totalLinearMetricPerSec(cur, xSol[k]);
            double bestComplexity = cur.complexity_weight;
            bool bestPref = cur.is_preferred_machine;
            std::optional<EvaluatedCandidate> bestAlt;
            double bestAltX = xSol[k];
            bool bestAltChangedRateInv = false;
            bool bestAltRateInvIncreased = false;
            bool bestAltUsedSevereBudget = false;
            std::vector<std::pair<size_t, double>> bestAltOmittedExcess;

            auto tryRightSizeCandidate = [&](EvaluatedCandidate altCand) {
                const bool altPref = altCand.is_preferred_machine;
                const bool allowRateInvInc =
                    enforceMetricCap && req.objective == GeneratorObjectiveKind::Balanced;
                double alpha = 1.0;
                bool rateInvChanged = false;
                double rateInvDeltaPerCraft = 0.0;
                std::vector<std::pair<size_t, double>> omittedExcess;
                if (!checkProportionalStoich(cur, altCand, xSol[k], alpha, rateInvChanged,
                                             omittedExcess, allowRateInvInc, &rateInvDeltaPerCraft)) {
                    return;
                }

                const double altX = xSol[k] * alpha;
                const double altMachCnt = altX * altCand.craft_time_s;
                // Must never increase built machine count (<= curBuilt); also permit downsizing
                // 0-built sub-nanomachine rows (curMach <= kZeroEps) when utilization rises.
                if (!std::isfinite(altMachCnt) || altMachCnt <= 0.0 ||
                    (curMach <= kZeroEps && altMachCnt <= curMach * (1.0 + 1e-6)) ||
                    altMachCnt > curBuilt + 1e-6) {
                    return;
                }
                const double altBuilt = std::max(1.0, std::ceil(std::max(0.0, altMachCnt - 1e-6)));
                if (altBuilt > bestBuilt + 1e-6) {
                    return;
                }
                const double altMetPerS = enforceMetricCap ? metricPerSec(altCand, altX) : 0.0;
                const bool curTinySingle =
                    enforceMetricCap &&
                    req.objective == GeneratorObjectiveKind::Balanced &&
                    curBuilt <= 1.0 + 1e-6 &&
                    curMach < 0.25 &&
                    altBuilt <= 1.0 + 1e-6;
                const double negPowerAllowance = curTinySingle
                    ? std::min(remainingNegPowerBudget,
                               std::max(1.0, 0.001 * totalFactoryPrimaryMet))
                    : 0.0;
                const bool curSevereTinyJump =
                    curTinySingle &&
                    curMach < 0.05 &&
                    altMachCnt >= 4.0 * curMach &&
                    remainingSevereTinyBudget > 1e-9 &&
                    altMetPerS <= curMetPerS * 1.95 + 1e-9;
                const double severePowerAllowance = curSevereTinyJump
                    ? std::min(remainingSevereTinyBudget,
                               std::max(8.0, 0.03 * totalFactoryPrimaryMet))
                    : 0.0;
                const double allowedPowerDelta = std::max(negPowerAllowance, severePowerAllowance);
                const double rateInvDeltaPerSec = rateInvDeltaPerCraft * xSol[k];
                const bool rateInvIncreased = (rateInvDeltaPerSec > 1e-9 + 1e-6 * std::max(1.0, curMetPerS));
                if (rateInvIncreased && rateInvDeltaPerSec > allowedPowerDelta + 1e-9) {
                    return;
                }
                if (enforceMetricCap) {
                    if (altMetPerS > curMetPerS * (1.0 + 1e-6) + 1e-9 + allowedPowerDelta) {
                        return;
                    }
                }
                const bool usedSevere =
                    curSevereTinyJump &&
                    (altMetPerS > curMetPerS * (1.0 + 1e-6) + 1e-9 + negPowerAllowance);

                const double altLinearMet = totalLinearMetricPerSec(altCand, altX);
                const double altComplexity = altCand.complexity_weight;
                const double cwTol = 1e-6 * std::max(1.0, std::max(altComplexity, bestComplexity));
                const bool lowerComplexity = altComplexity < bestComplexity - cwTol;
                const bool sameComplexity = std::abs(altComplexity - bestComplexity) <= cwTol;
                bool strictlyBetter = false;
                if (altPref != bestPref) {
                    strictlyBetter = altPref && !bestPref;
                } else if (enforceMetricCap) {
                    const bool fewerBuilt = altBuilt < bestBuilt - 1e-6;
                    const bool sameBuilt = std::abs(altBuilt - bestBuilt) <= 1e-6;
                    const bool sameUtil = std::abs(altMachCnt - bestMach) <= 1e-6 * std::max(1.0, bestMach);
                    if (curTinySingle && sameBuilt) {
                        // Transitive, probe-order-independent selection among admitted candidates:
                        //  - Tier A (well-utilized >= 0.25) always beats Tier B (< 0.25).
                        //  - Within Tier A: lower complexity_weight, then lower power, then higher utilization, then linear metric.
                        //  - Within Tier B: lower complexity_weight, then higher utilization, then lower power, then linear metric.
                        const bool altWellSized = (altMachCnt >= 0.25);
                        const bool bestWellSized = (bestMach >= 0.25);
                        const bool altNonGhost = (altMachCnt >= 1e-7);
                        const bool bestNonGhost = (bestMach >= 1e-7);
                        const bool lowerMet = altMetPerS < bestPrimaryMet * (1.0 - 1e-6) - 1e-9;
                        const bool sameMet =
                            std::abs(altMetPerS - bestPrimaryMet) <= 1e-6 * std::max(1.0, bestPrimaryMet) + 1e-9;
                        if (altWellSized != bestWellSized) {
                            strictlyBetter = altWellSized;
                        } else if (altNonGhost != bestNonGhost) {
                            strictlyBetter = altNonGhost;
                        } else if (!sameComplexity) {
                            strictlyBetter = lowerComplexity;
                        } else if (altWellSized) {
                            strictlyBetter =
                                lowerMet ||
                                (sameMet && altMachCnt > bestMach * (1.0 + 1e-6) + 1e-12) ||
                                (sameMet && sameUtil &&
                                 altLinearMet < bestLinearMet * (1.0 - 1e-6) - 1e-12);
                        } else {
                            strictlyBetter =
                                (altMachCnt > bestMach * (1.0 + 1e-6) + 1e-12) ||
                                (sameUtil && lowerMet) ||
                                (sameUtil && sameMet &&
                                 altLinearMet < bestLinearMet * (1.0 - 1e-6) - 1e-12);
                        }
                    } else {
                        const bool lowerMet = altMetPerS < bestPrimaryMet * (1.0 - 1e-6) - 1e-9;
                        const bool sameMet =
                            std::abs(altMetPerS - bestPrimaryMet) <= 1e-6 * std::max(1.0, bestPrimaryMet) + 1e-9;
                        strictlyBetter =
                            lowerMet ||
                            (sameMet && fewerBuilt) ||
                            (sameMet && sameBuilt && lowerComplexity) ||
                            (sameMet && sameBuilt && sameComplexity &&
                             altMachCnt > bestMach * (1.0 + 1e-6) + 1e-12) ||
                            (sameMet && sameBuilt && sameComplexity && sameUtil &&
                             altLinearMet < bestLinearMet * (1.0 - 1e-6) - 1e-12);
                    }
                } else {
                    const bool sameUtil =
                        std::abs(altMachCnt - bestMach) <= 1e-6 * std::max(1.0, bestMach);
                    strictlyBetter =
                        (altMachCnt > bestMach * (1.0 + 1e-6) + 1e-12) ||
                        (sameUtil && altLinearMet < bestLinearMet * (1.0 - 1e-6) - 1e-12);
                }
                if (strictlyBetter) {
                    bestBuilt = altBuilt;
                    bestMach = altMachCnt;
                    bestPrimaryMet = altMetPerS;
                    bestLinearMet = altLinearMet;
                    bestComplexity = altComplexity;
                    bestPref = altPref;
                    bestAlt = std::move(altCand);
                    bestAltX = altX;
                    bestAltChangedRateInv = rateInvChanged;
                    bestAltRateInvIncreased = rateInvIncreased;
                    bestAltUsedSevereBudget = usedSevere;
                    bestAltOmittedExcess = std::move(omittedExcess);
                }
            };
            auto tryRightSizeEval = [&](uint32_t altMIdx,
                                        const std::string& altMid,
                                        bool altPref,
                                        const std::unordered_map<std::string, gamedata::ParamValue>& altParams,
                                        const gamedata::NodeEval& altEval) {
                EvaluatedCandidate altCand;
                if (!buildRightSizeCandidate(cur.recipe_idx, altMIdx, altMid, altParams, altEval,
                                             altPref, cur.is_alternate, altCand)) {
                    return;
                }
                tryRightSizeCandidate(std::move(altCand));
            };

            for (const std::string& altMid : compatMachines) {
                if (pinToCurMachine && altMid != cur.machine_id) continue;
                const auto mit = pkg->machine_index.find(altMid);
                if (mit == pkg->machine_index.end()) continue;
                const uint32_t altMIdx = static_cast<uint32_t>(mit->second);
                const bool altPref = (preferredMachineRank.count(altMid) > 0);
                // Never downgrade a user-starred preferred machine to a non-preferred machine
                if (bestPref && !altPref) continue;

                const gamedata::Machine& altMach = pkg->machines[altMIdx];
                const gamedata::Profile* altProf = pkg->findProfile(altMach.profile);
                auto aepIt = (altProf != nullptr) ? profAutoEnumParams.find(altProf->id) : profAutoEnumParams.end();
                const bool altHasAutoEnum = (aepIt != profAutoEnumParams.end() && !aepIt->second.empty());

                if (altMid == cur.machine_id && !altHasAutoEnum) continue;

                std::unordered_map<std::string, gamedata::ParamValue> baseExplicitParams;
                const bool hasCustomOrChoice =
                    !req.default_param_overrides.empty() ||
                    index.m_recipeHasResourceParam[cur.recipe_idx] != 0 ||
                    machineHasExtraResourceParam[altMIdx] != 0;

                if (hasCustomOrChoice && altProf != nullptr) {
                    for (const std::string& pid : altProf->params) {
                        if (auto ovIt = req.default_param_overrides.find(pid);
                            ovIt != req.default_param_overrides.end()) {
                            baseExplicitParams[pid] = ovIt->second;
                        } else if (const auto* pdef = pkg->findParameter(pid);
                                   pdef != nullptr && pdef->type == gamedata::ParameterType::ResourceChoice) {
                            if (auto curIt = cur.params.find(pid); curIt != cur.params.end()) {
                                baseExplicitParams[pid] = curIt->second;
                            }
                        }
                    }
                }

                // 0. Check already-evaluated Stage D candidates for (cur.recipe_idx, altMIdx)
                //    to avoid redundant evaluateNode calls for matching enum keys.
                std::unordered_set<std::string> seenEnumKeys;
                if (altHasAutoEnum && aepIt->second.size() == 1) {
                    const uint64_t rmKey =
                        (static_cast<uint64_t>(cur.recipe_idx) << 32) |
                        static_cast<uint64_t>(altMIdx);
                    if (auto rmit = candsByRecMach.find(rmKey); rmit != candsByRecMach.end()) {
                        const std::string& onlyPid = aepIt->second.front().param_id;
                        for (size_t ci : rmit->second) {
                            if (ci == k) continue;
                            materializeCandidateParams(*pkg, candidates[ci]);
                            if (auto pkIt = candidates[ci].params.find(onlyPid);
                                pkIt != candidates[ci].params.end() && pkIt->second.isString()) {
                                seenEnumKeys.insert(pkIt->second.asString());
                            }
                            tryRightSizeCandidate(candidates[ci]);
                        }
                    }
                }

                // 1. Probe baseline (lowest allowed tier / pack default) for altMid
                const gamedata::NodeEval baseAltEval = gamedata::evaluateNode(
                    *pkg, altMid, rec.id, baseExplicitParams, globals, {},
                    /*collectUi=*/false, /*linearMetricsOnly=*/true);
                tryRightSizeEval(altMIdx, altMid, altPref, baseExplicitParams, baseAltEval);

                // 2. If altMid has (Auto) enum parameter(s), probe tier-capped options so e.g.
                //    0.12 EV downsizes to 0.96 LV or 0.48 MV (closest to 1.0 utilization <= 1.0)
                if (altHasAutoEnum &&
                    baseAltEval.status != gamedata::EvalStatus::BLOCKED &&
                    baseAltEval.status != gamedata::EvalStatus::ERROR) {
                    for (const auto& aep : aepIt->second) {
                        auto visIt = baseAltEval.param_visible.find(aep.param_id);
                        if (visIt != baseAltEval.param_visible.end() && !visIt->second) continue;

                        std::string baseKey;
                        if (auto rkIt = baseAltEval.resolved_params.find(aep.param_id);
                            rkIt != baseAltEval.resolved_params.end() && rkIt->second.isString()) {
                            baseKey = rkIt->second.asString();
                        }
                        std::string curKey;
                        if (altMid == cur.machine_id) {
                            if (auto ckIt = cur.params.find(aep.param_id);
                                ckIt != cur.params.end() && ckIt->second.isString()) {
                                curKey = ckIt->second.asString();
                            }
                        }

                        // Probe from index 0 (not just above baseKey) across all tier-capped options
                        // (up to 32) so active nodes can downsize from default_expr or match endgame tiers.
                        constexpr size_t kMaxRightSizeEnumOptions = 32;
                        size_t probed = 0;
                        for (size_t oi = 0; oi < aep.oset->options.size() && probed < kMaxRightSizeEnumOptions; ++oi) {
                            const auto& opt = aep.oset->options[oi];
                            if (opt.key == baseKey || opt.key == curKey) continue;
                            if (aepIt->second.size() == 1 && seenEnumKeys.count(opt.key) > 0) {
                                // Already evaluated in Stage D; skip redundant evaluateNode unless
                                // not yet considered — re-evaluating only unprobed keys keeps Stage 3c fast.
                                continue;
                            }
                            if (aep.tier_cap.has_value()) {
                                const auto val = optionNumericAttr(*aep.oset, opt, aep.tier_cap->attr_name);
                                if (val.has_value() && *val > aep.tier_cap->cap_value + 1e-9) {
                                    continue;
                                }
                            }
                            ++probed;
                            auto trialParams = baseExplicitParams;
                            trialParams[aep.param_id] = gamedata::ParamValue::string(opt.key);
                            const gamedata::NodeEval trialEval = gamedata::evaluateNode(
                                *pkg, altMid, rec.id, trialParams, globals, {},
                                /*collectUi=*/false, /*linearMetricsOnly=*/true);
                            if (trialEval.status == gamedata::EvalStatus::BLOCKED ||
                                trialEval.status == gamedata::EvalStatus::ERROR) {
                                continue;
                            }
                            auto rkIt = trialEval.resolved_params.find(aep.param_id);
                            if (rkIt == trialEval.resolved_params.end() ||
                                !rkIt->second.isString() ||
                                rkIt->second.asString() != opt.key) {
                                continue;
                            }
                            tryRightSizeEval(altMIdx, altMid, altPref, trialParams, trialEval);
                        }
                    }
                }
            }

            if (bestAlt.has_value()) {
                if (bestPrimaryMet > curMetPerS) {
                    const double delta = bestPrimaryMet - curMetPerS;
                    if (bestAltUsedSevereBudget) {
                        remainingSevereTinyBudget = std::max(0.0, remainingSevereTinyBudget - delta);
                    } else {
                        remainingNegPowerBudget = std::max(0.0, remainingNegPowerBudget - delta);
                        remainingSevereTinyBudget = std::max(0.0, remainingSevereTinyBudget - delta);
                    }
                }
                if (bestAltChangedRateInv && bestAltRateInvIncreased) {
                    rateInvIncBackups.push_back(RateInvSwapBackup{k, candidates[k], xSol[k]});
                    anyRateInvPowerIncreased = true;
                }
                candidates[k] = std::move(*bestAlt);
                xSol[k] = bestAltX;
                for (const auto& [slot, dropRate] : bestAltOmittedExcess) {
                    sSol[slot] = std::max(0.0, sSol[slot] - dropRate);
                }
                if (bestAltChangedRateInv && !bestAltRateInvIncreased) {
                    anyRateInvPowerReduced = true;
                }
            }

            // Secondary non-tier Enum parameter downsizing (strictly power-neutral or better):
            // if a single built machine is still severely under-utilized (< 0.25), probe visible
            // non-auto Enum params on its profile (e.g. hatch_amps=4a -> 2a_single) so throughput
            // multipliers shrink without altering stoichiometry or increasing power.
            const double postMach = xSol[k] * candidates[k].craft_time_s;
            if (postMach > 0.0 && postMach < 0.25 && curBuilt <= 1.0 + 1e-6) {
                const gamedata::Profile* secProf = pkg->findProfile(pkg->machines[candidates[k].machine_idx].profile);
                if (secProf != nullptr) {
                    std::unordered_set<std::string> autoParamIds;
                    if (auto aepIt = profAutoEnumParams.find(secProf->id); aepIt != profAutoEnumParams.end()) {
                        for (const auto& aep : aepIt->second) {
                            autoParamIds.insert(aep.param_id);
                        }
                    }
                    const double secCurMet = enforceMetricCap ? metricPerSec(candidates[k], xSol[k]) : 0.0;
                    for (const std::string& pid : secProf->params) {
                        if (req.default_param_overrides.count(pid) > 0 || autoParamIds.count(pid) > 0) {
                            continue;
                        }
                        const gamedata::ParameterDef* pdef = pkg->findParameter(pid);
                        if (pdef == nullptr || pdef->type != gamedata::ParameterType::Enum ||
                            pdef->option_set.empty()) {
                            continue;
                        }
                        const gamedata::OptionSet* oset = pkg->findOptionSet(pdef->option_set);
                        if (oset == nullptr || oset->options.size() <= 1) continue;
                        auto curKeyIt = candidates[k].params.find(pid);
                        if (curKeyIt == candidates[k].params.end() || !curKeyIt->second.isString()) continue;
                        const std::string curKey = curKeyIt->second.asString();

                        std::unordered_map<std::string, gamedata::ParamValue> baseSecParams;
                        for (const std::string& spid : secProf->params) {
                            if (auto pit = candidates[k].params.find(spid); pit != candidates[k].params.end()) {
                                baseSecParams[spid] = pit->second;
                            }
                        }

                        double bestSecMach = xSol[k] * candidates[k].craft_time_s;
                        double bestSecMet = secCurMet;
                        double bestSecLin = totalLinearMetricPerSec(candidates[k], xSol[k]);
                        std::optional<EvaluatedCandidate> bestSecCand;
                        double bestSecX = xSol[k];
                        bool bestSecRateInvChanged = false;
                        std::vector<std::pair<size_t, double>> bestSecOmittedExcess;

                        constexpr size_t kMaxSecondaryEnumOptions = 8;
                        size_t secProbed = 0;
                        for (const auto& opt : oset->options) {
                            if (secProbed >= kMaxSecondaryEnumOptions) break;
                            if (opt.key == curKey) continue;
                            ++secProbed;
                            auto trialParams = baseSecParams;
                            trialParams[pid] = gamedata::ParamValue::string(opt.key);
                            const gamedata::NodeEval trialEval = gamedata::evaluateNode(
                                *pkg, candidates[k].machine_id, rec.id, trialParams, globals, {},
                                /*collectUi=*/false, /*linearMetricsOnly=*/true);
                            if (trialEval.status == gamedata::EvalStatus::BLOCKED ||
                                trialEval.status == gamedata::EvalStatus::ERROR) {
                                continue;
                            }
                            if (auto visIt = trialEval.param_visible.find(pid);
                                visIt != trialEval.param_visible.end() && !visIt->second) {
                                continue;
                            }
                            if (auto rkIt = trialEval.resolved_params.find(pid);
                                rkIt == trialEval.resolved_params.end() ||
                                !rkIt->second.isString() ||
                                rkIt->second.asString() != opt.key) {
                                continue;
                            }
                            EvaluatedCandidate altCand;
                            if (!buildRightSizeCandidate(
                                    candidates[k].recipe_idx, candidates[k].machine_idx,
                                    candidates[k].machine_id, trialParams, trialEval,
                                    candidates[k].is_preferred_machine, candidates[k].is_alternate,
                                    altCand)) {
                                continue;
                            }
                            double alpha = 1.0;
                            bool rateInvChanged = false;
                            double rateInvDeltaPerCraft = 0.0;
                            std::vector<std::pair<size_t, double>> omittedExcess;
                            if (!checkProportionalStoich(
                                    candidates[k], altCand, xSol[k], alpha, rateInvChanged,
                                    omittedExcess, /*allowRateInvIncrease=*/false, &rateInvDeltaPerCraft)) {
                                continue;
                            }
                            const double altX = xSol[k] * alpha;
                            const double altMach = altX * altCand.craft_time_s;
                            if (!std::isfinite(altMach) || altMach <= 0.0 || altMach > 1.0 + 1e-6) {
                                continue;
                            }
                            const double altMet = enforceMetricCap ? metricPerSec(altCand, altX) : 0.0;
                            if (enforceMetricCap && altMet > secCurMet * (1.0 + 1e-6) + 1e-9) {
                                continue;
                            }
                            const double altLin = totalLinearMetricPerSec(altCand, altX);
                            const bool higherUtil = altMach > bestSecMach * (1.0 + 1e-6) + 1e-12;
                            const bool sameUtil =
                                std::abs(altMach - bestSecMach) <= 1e-6 * std::max(1.0, bestSecMach);
                            const bool betterTie =
                                (enforceMetricCap && altMet < bestSecMet * (1.0 - 1e-6) - 1e-9) ||
                                (altLin < bestSecLin * (1.0 - 1e-6) - 1e-12);
                            if (higherUtil || (sameUtil && betterTie)) {
                                bestSecMach = altMach;
                                bestSecMet = altMet;
                                bestSecLin = altLin;
                                bestSecCand = std::move(altCand);
                                bestSecX = altX;
                                bestSecRateInvChanged = rateInvChanged;
                                bestSecOmittedExcess = std::move(omittedExcess);
                            }
                        }
                        if (bestSecCand.has_value()) {
                            candidates[k] = std::move(*bestSecCand);
                            xSol[k] = bestSecX;
                            for (const auto& [slot, dropRate] : bestSecOmittedExcess) {
                                sSol[slot] = std::max(0.0, sSol[slot] - dropRate);
                            }
                            if (bestSecRateInvChanged) {
                                anyRateInvPowerReduced = true;
                            }
                        }
                    }
                }
            }
        }

        // If Stage 3c downsized any machine whose rate_invariant input port (e.g. eu_in)
        // changed, re-solve a tiny fixed-support mass-balance LP on the active candidates so
        // upstream power generators & inputs adjust cleanly with 100% WYSIWYG parity.
        auto runRightSizeRebal = [&](bool allowScaleUp) -> bool {
            std::vector<size_t> activeKs;
            for (size_t k = 0; k < numCands; ++k) {
                if (xSol[k] > 0.0) activeKs.push_back(k);
            }
            if (activeKs.empty()) return true;

            const std::vector<double> preX = xSol;
            const std::vector<double> preU = uSol;
            const std::vector<double> preS = sSol;
            auto evalRawAt = [&](const std::vector<double>& xs, const std::vector<double>& us) -> double {
                double sum = 0.0;
                for (size_t c = 0; c < numConeRes; ++c) {
                    if (costRaw.u[c] > 0.0) sum += costRaw.u[c] * (us[c] / resScale[c]);
                }
                for (size_t k : activeKs) {
                    if (costRaw.x[k] > 0.0) sum += costRaw.x[k] * (xs[k] / candScale[k]);
                }
                return sum;
            };
            const double preRaw = evalRawAt(preX, preU);

            auto rebal = createGlopSolver("ProductionGeneratorRightSizeRebal");
            std::vector<MPVariable*> rx(numCands, nullptr);
            const double scaleUpFactor = allowScaleUp
                ? (1.0 + std::max(0.02, req.simplicity_tolerance))
                : (1.0 + 1e-5);
            for (size_t k : activeKs) {
                const double ubCrafts = xSol[k] * scaleUpFactor;
                rx[k] = rebal->MakeNumVar(0.0, ubCrafts / candScale[k], "rx_" + std::to_string(k));
            }
            std::vector<MPVariable*> ru(numConeRes, nullptr);
            std::vector<MPVariable*> rs(numConeRes, nullptr);
            for (size_t c = 0; c < numConeRes; ++c) {
                const uint32_t resIdx = coneResources[c];
                if (hasExternalVar[c]) {
                    const double ub = (orphanGuardActive && c < orphanZeroLocked.size() && orphanZeroLocked[c])
                        ? 0.0
                        : (inputUnlimited[resIdx] ? kInf : (inputCap[resIdx] / resScale[c]));
                    ru[c] = rebal->MakeNumVar(0.0, ub, "ru_" + std::to_string(c));
                }
                const auto [rsLb, rsUb] = sBoundsForSlot(c, /*enforceCoProdFloor=*/true);
                rs[c] = rebal->MakeNumVar(rsLb, rsUb, "rs_" + std::to_string(c));
            }
            std::vector<std::vector<std::pair<size_t, double>>> rebalRows(numConeRes);
            for (size_t k : activeKs) {
                std::map<uint32_t, double> net;
                for (const auto& [resIdx, amt] : candidates[k].out_amounts) net[resIdx] += amt;
                for (const auto& [resIdx, amt] : candidates[k].in_amounts) net[resIdx] -= amt;
                for (const auto& [resIdx, coeff] : net) {
                    if (std::abs(coeff) <= 1e-12) continue;
                    const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                    rebalRows[c].emplace_back(k, coeff * (candScale[k] / resScale[c]));
                }
            }
            for (size_t c = 0; c < numConeRes; ++c) {
                if (rebalRows[c].empty() && demandByCone[c] <= 0.0 &&
                    !(c < coProductFloorScaled.size() && coProductFloorScaled[c] > 0.0)) continue;
                const double rhs = demandByCone[c] / resScale[c];
                MPConstraint* row = rebal->MakeRowConstraint(rhs, rhs);
                if (ru[c] != nullptr) row->SetCoefficient(ru[c], 1.0);
                for (const auto& [k, coeff] : rebalRows[c]) {
                    row->SetCoefficient(rx[k], coeff);
                }
                row->SetCoefficient(rs[c], -1.0);
            }
            LpTerms rebalTerms;
            for (size_t c = 0; c < numConeRes; ++c) {
                if (ru[c] != nullptr && costRaw.u[c] > 0.0) {
                    rebalTerms.emplace_back(ru[c], costRaw.u[c]);
                }
                if (rs[c] != nullptr && costByp.s[c] > 0.0) {
                    rebalTerms.emplace_back(rs[c], 1e-2 * costByp.s[c]);
                }
            }
            for (size_t k : activeKs) {
                if (costRaw.x[k] > 0.0) {
                    rebalTerms.emplace_back(rx[k], costRaw.x[k]);
                }
                rebalTerms.emplace_back(rx[k], balancedMachAlpha * candidates[k].craft_time_s * candScale[k]);
            }
            double rebalObj = 0.0;
            if (rebalTerms.empty() || solveMinimizeStage(*rebal, rebalTerms, rebalObj) != MPSolver::OPTIMAL) {
                return false;
            }
            std::vector<double> newX = xSol;
            std::vector<double> newU = uSol;
            std::vector<double> newS = sSol;
            for (size_t k : activeKs) {
                const double crafts = cleanScaledVal(rx[k]) * candScale[k];
                const double mach = crafts * candidates[k].craft_time_s;
                const double maxFlow = crafts * candMaxPortAmt[k];
                newX[k] = (maxFlow <= kZeroEps && mach <= kZeroEps) ? 0.0 : crafts;
            }
            for (size_t c = 0; c < numConeRes; ++c) {
                const double uVal = cleanScaledVal(ru[c]) * resScale[c];
                const double sVal = cleanScaledVal(rs[c]) * resScale[c];
                newU[c] = (uVal <= 1e-12) ? 0.0 : uVal;
                newS[c] = (sVal <= 1e-12) ? 0.0 : sVal;
            }
            if (allowScaleUp) {
                const double newRaw = evalRawAt(newX, newU);
                const double rawBudget = preRaw * (1.0 + std::max(0.01, req.simplicity_tolerance)) + 1e-6;
                if (newRaw > rawBudget) {
                    return false;
                }
            }
            xSol = std::move(newX);
            uSol = std::move(newU);
            sSol = std::move(newS);
            stripDustFlow(*this);
            return true;
        };

        if (anyRateInvPowerReduced || anyRateInvPowerIncreased) {
            if (!runRightSizeRebal(anyRateInvPowerIncreased) && anyRateInvPowerIncreased) {
                for (auto& bk : rateInvIncBackups) {
                    candidates[bk.k] = std::move(bk.prev_cand);
                    xSol[bk.k] = bk.prev_x;
                }
                if (anyRateInvPowerReduced) {
                    runRightSizeRebal(/*allowScaleUp=*/false);
                }
            }
        }
    }

    // Prune primal-tolerance phantom recipes: on wide-ratio cones (e.g. 1e8 EU/t + 128k L EHE),
    // GLOP's 1e-6 primal feasibility tolerance can leave an active recipe whose non-external input
    // has effectively zero supply (totalSupply <= 1e-3 * requiredInput). Cascade-prune such
    // unbacked recipes and rebalance the remaining active support cleanly before Stage F synthesis.
    {
        std::vector<uint8_t> keepCand(numCands, 0);
        bool anyPruned = false;
        for (size_t k = 0; k < numCands; ++k) {
            if (xSol[k] <= 0.0) continue;
            const double mVal = xSol[k] * candidates[k].craft_time_s;
            if (mVal <= kZeroEps) {
                bool suppliesTarget = false;
                for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
                    if (!isTargetRes[resIdx]) continue;
                    const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                    if (amt * xSol[k] > 1e-5 * std::max(1e-12, demandByCone[c])) {
                        suppliesTarget = true;
                        break;
                    }
                }
                if (!suppliesTarget) {
                    anyPruned = true;
                    continue;
                }
            }
            keepCand[k] = 1;
        }
        while (true) {
            std::vector<double> sup(numConeRes, 0.0);
            for (size_t c = 0; c < numConeRes; ++c) {
                if (hasExternalVar[c]) sup[c] += uSol[c];
            }
            for (size_t k = 0; k < numCands; ++k) {
                if (!keepCand[k]) continue;
                for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
                    sup[static_cast<size_t>(resToConeSlot[resIdx])] += amt * xSol[k];
                }
            }
            bool changedThisPass = false;
            for (size_t k = 0; k < numCands; ++k) {
                if (!keepCand[k]) continue;
                bool missingSupply = false;
                for (const auto& [resIdx, amt] : candidates[k].in_amounts) {
                    const double reqFlow = amt * xSol[k];
                    if (reqFlow <= kZeroEps) continue;
                    const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                    if (!hasExternalVar[c] && sup[c] <= 1e-3 * reqFlow) {
                        missingSupply = true;
                        break;
                    }
                }
                if (missingSupply) {
                    keepCand[k] = 0;
                    changedThisPass = true;
                    anyPruned = true;
                }
            }
            if (!changedThisPass) break;
        }

        if (anyPruned) {
            std::vector<size_t> survKs;
            for (size_t k = 0; k < numCands; ++k) {
                if (keepCand[k]) survKs.push_back(k);
            }
            if (!survKs.empty()) {
                auto rebal = createGlopSolver("ProductionGeneratorPhantomRebal");
                std::vector<MPVariable*> rx(numCands, nullptr);
                for (size_t k : survKs) {
                    rx[k] = rebal->MakeNumVar(0.0, kInf, "prx_" + std::to_string(k));
                }
                std::vector<MPVariable*> ru(numConeRes, nullptr);
                std::vector<MPVariable*> rs(numConeRes, nullptr);
                for (size_t c = 0; c < numConeRes; ++c) {
                    const uint32_t resIdx = coneResources[c];
                    if (hasExternalVar[c]) {
                        const double ub = (orphanGuardActive && c < orphanZeroLocked.size() && orphanZeroLocked[c])
                            ? 0.0
                            : (inputUnlimited[resIdx] ? kInf : (inputCap[resIdx] / resScale[c]));
                        ru[c] = rebal->MakeNumVar(0.0, ub, "pru_" + std::to_string(c));
                    }
                    const auto [rsLb, rsUb] = sBoundsForSlot(c, /*enforceCoProdFloor=*/true);
                    rs[c] = rebal->MakeNumVar(rsLb, rsUb, "prs_" + std::to_string(c));
                }
                std::vector<std::vector<std::pair<size_t, double>>> rebalRows(numConeRes);
                for (size_t k : survKs) {
                    std::map<uint32_t, double> net;
                    for (const auto& [resIdx, amt] : candidates[k].out_amounts) net[resIdx] += amt;
                    for (const auto& [resIdx, amt] : candidates[k].in_amounts) net[resIdx] -= amt;
                    for (const auto& [resIdx, coeff] : net) {
                        if (std::abs(coeff) <= 1e-12) continue;
                        const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                        rebalRows[c].emplace_back(k, coeff * (candScale[k] / resScale[c]));
                    }
                }
                for (size_t c = 0; c < numConeRes; ++c) {
                    if (rebalRows[c].empty() && demandByCone[c] <= 0.0 &&
                    !(c < coProductFloorScaled.size() && coProductFloorScaled[c] > 0.0)) continue;
                    const double rhs = demandByCone[c] / resScale[c];
                    MPConstraint* row = rebal->MakeRowConstraint(rhs, rhs);
                    if (ru[c] != nullptr) row->SetCoefficient(ru[c], 1.0);
                    for (const auto& [k, coeff] : rebalRows[c]) {
                        row->SetCoefficient(rx[k], coeff);
                    }
                    row->SetCoefficient(rs[c], -1.0);
                }
                LpTerms rebalTerms;
                for (size_t c = 0; c < numConeRes; ++c) {
                    if (ru[c] != nullptr && costRaw.u[c] > 0.0) {
                        rebalTerms.emplace_back(ru[c], costRaw.u[c]);
                    }
                    if (rs[c] != nullptr && costByp.s[c] > 0.0) {
                        rebalTerms.emplace_back(rs[c], 1e-2 * costByp.s[c]);
                    }
                }
                for (size_t k : survKs) {
                    if (costRaw.x[k] > 0.0) {
                        rebalTerms.emplace_back(rx[k], costRaw.x[k]);
                    }
                    rebalTerms.emplace_back(rx[k], balancedMachAlpha * candidates[k].craft_time_s * candScale[k]);
                }
                double rebalObj = 0.0;
                if (!rebalTerms.empty() && solveMinimizeStage(*rebal, rebalTerms, rebalObj) == MPSolver::OPTIMAL) {
                    std::fill(xSol.begin(), xSol.end(), 0.0);
                    for (size_t k : survKs) {
                        const double crafts = cleanScaledVal(rx[k]) * candScale[k];
                        const double mach = crafts * candidates[k].craft_time_s;
                        const double maxFlow = crafts * candMaxPortAmt[k];
                        xSol[k] = (maxFlow <= kZeroEps && mach <= kZeroEps) ? 0.0 : crafts;
                    }
                    for (size_t c = 0; c < numConeRes; ++c) {
                        const double uVal = cleanScaledVal(ru[c]) * resScale[c];
                        const double sVal = cleanScaledVal(rs[c]) * resScale[c];
                        uSol[c] = (uVal <= 1e-12) ? 0.0 : uVal;
                        sSol[c] = (sVal <= 1e-12) ? 0.0 : sVal;
                    }
                    stripDustFlow(*this);
                }
            }
        }
    }

    // Guarded non-target ghost-node (< 1e-7 machines) cleanup pass:
    // If an active non-target recipe runs at < 1e-7 machines (e.g. from LP fallback or trace
    // tie-breaks), attempt to drop all such nodes in a single fixed-support GLOP rebalance
    // and commit ONLY if OPTIMAL and within the primary objective budget (preserving genuinely
    // required trace intermediates in Strict mode).
    {
        std::vector<uint8_t> keepGhost(numCands, 0);
        std::vector<size_t> survGhostKs;
        bool anyGhostDrop = false;
        for (size_t k = 0; k < numCands; ++k) {
            if (xSol[k] <= 0.0) continue;
            const double mVal = xSol[k] * candidates[k].craft_time_s;
            if (mVal < 1e-7) {
                bool suppliesTarget = false;
                for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
                    if (!isTargetRes[resIdx]) continue;
                    const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                    if (amt * xSol[k] > 1e-5 * std::max(1e-12, demandByCone[c])) {
                        suppliesTarget = true;
                        break;
                    }
                }
                if (!suppliesTarget) {
                    anyGhostDrop = true;
                    continue;
                }
            }
            keepGhost[k] = 1;
            survGhostKs.push_back(k);
        }

        if (anyGhostDrop) {
            // Cascade-drop unbacked tiny non-target consumers (< 1e-4 machines) whose
            // non-external inputs were supplied solely by dropped < 1e-7 ghost nodes.
            while (true) {
                std::vector<double> sup(numConeRes, 0.0);
                for (size_t c = 0; c < numConeRes; ++c) {
                    if (hasExternalVar[c]) sup[c] += uSol[c];
                }
                for (size_t k = 0; k < numCands; ++k) {
                    if (!keepGhost[k]) continue;
                    for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
                        sup[static_cast<size_t>(resToConeSlot[resIdx])] += amt * xSol[k];
                    }
                }
                bool changedThisPass = false;
                for (size_t k = 0; k < numCands; ++k) {
                    if (!keepGhost[k]) continue;
                    const double mVal = xSol[k] * candidates[k].craft_time_s;
                    if (mVal >= 1e-4) continue;
                    bool suppliesTarget = false;
                    for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
                        if (!isTargetRes[resIdx]) continue;
                        const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                        if (amt * xSol[k] > 1e-5 * std::max(1e-12, demandByCone[c])) {
                            suppliesTarget = true;
                            break;
                        }
                    }
                    if (suppliesTarget) continue;
                    bool missingSupply = false;
                    for (const auto& [resIdx, amt] : candidates[k].in_amounts) {
                        const double reqFlow = amt * xSol[k];
                        if (reqFlow <= kZeroEps) continue;
                        const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                        if (!hasExternalVar[c] && sup[c] <= 1e-3 * reqFlow) {
                            missingSupply = true;
                            break;
                        }
                    }
                    if (missingSupply) {
                        keepGhost[k] = 0;
                        changedThisPass = true;
                    }
                }
                if (!changedThisPass) break;
            }
            survGhostKs.clear();
            for (size_t k = 0; k < numCands; ++k) {
                if (keepGhost[k]) survGhostKs.push_back(k);
            }
        }

        if (anyGhostDrop && !survGhostKs.empty()) {
            const LinearCost& ghostPrimaryCost =
                (req.objective == GeneratorObjectiveKind::MinimizeMachines ||
                 req.objective == GeneratorObjectiveKind::MinimizeNodes)
                    ? costMach
                    : ((req.byproduct_policy == GeneratorByproductPolicy::MinimizeStrict &&
                        req.objective != GeneratorObjectiveKind::MinimizeByproducts &&
                        req.objective != GeneratorObjectiveKind::CustomWeighted)
                           ? costPrimary
                           : costStage1);
            std::vector<double> preXScaled(numCands, 0.0);
            std::vector<double> preUScaled(numConeRes, 0.0);
            std::vector<double> preSScaled(numConeRes, 0.0);
            for (size_t k = 0; k < numCands; ++k) preXScaled[k] = xSol[k] / candScale[k];
            for (size_t c = 0; c < numConeRes; ++c) {
                preUScaled[c] = uSol[c] / resScale[c];
                preSScaled[c] = sSol[c] / resScale[c];
            }
            const double prePrimary = ghostPrimaryCost.evaluate(preXScaled, preUScaled, preSScaled);

            auto rebal = createGlopSolver("ProductionGeneratorGhostRebal");
            std::vector<MPVariable*> rx(numCands, nullptr);
            for (size_t k : survGhostKs) {
                rx[k] = rebal->MakeNumVar(0.0, kInf, "gx_" + std::to_string(k));
            }
            std::vector<MPVariable*> ru(numConeRes, nullptr);
            std::vector<MPVariable*> rs(numConeRes, nullptr);
            for (size_t c = 0; c < numConeRes; ++c) {
                const uint32_t resIdx = coneResources[c];
                if (hasExternalVar[c]) {
                    const double ub = (orphanGuardActive && c < orphanZeroLocked.size() && orphanZeroLocked[c])
                        ? 0.0
                        : (inputUnlimited[resIdx] ? kInf : (inputCap[resIdx] / resScale[c]));
                    ru[c] = rebal->MakeNumVar(0.0, ub, "gu_" + std::to_string(c));
                }
                const auto [rsLb, rsUb] = sBoundsForSlot(c, /*enforceCoProdFloor=*/true);
                rs[c] = rebal->MakeNumVar(rsLb, rsUb, "gs_" + std::to_string(c));
            }
            std::vector<std::vector<std::pair<size_t, double>>> gRows(numConeRes);
            for (size_t k : survGhostKs) {
                std::map<uint32_t, double> net;
                for (const auto& [resIdx, amt] : candidates[k].out_amounts) net[resIdx] += amt;
                for (const auto& [resIdx, amt] : candidates[k].in_amounts) net[resIdx] -= amt;
                for (const auto& [resIdx, coeff] : net) {
                    if (std::abs(coeff) <= 1e-12) continue;
                    const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                    gRows[c].emplace_back(k, coeff * (candScale[k] / resScale[c]));
                }
            }
            for (size_t c = 0; c < numConeRes; ++c) {
                if (gRows[c].empty() && demandByCone[c] <= 0.0 &&
                    !(c < coProductFloorScaled.size() && coProductFloorScaled[c] > 0.0)) continue;
                const double rhs = demandByCone[c] / resScale[c];
                MPConstraint* row = rebal->MakeRowConstraint(rhs, rhs);
                if (ru[c] != nullptr) row->SetCoefficient(ru[c], 1.0);
                for (const auto& [k, coeff] : gRows[c]) {
                    row->SetCoefficient(rx[k], coeff);
                }
                row->SetCoefficient(rs[c], -1.0);
            }
            LinearCost gCost = ghostPrimaryCost;
            gCost.addScaled(costByp, 1e-2);
            const LpTerms gTerms = bindLinearCost(gCost, rx, ru, rs);
            double gObj = 0.0;
            if (!gTerms.empty() &&
                solveMinimizeStage(*rebal, gTerms, gObj, nullptr,
                                   /*allowFeasTolRelaxOnInfeasible=*/true) == MPSolver::OPTIMAL) {
                std::vector<double> newXScaled(numCands, 0.0);
                std::vector<double> newUScaled(numConeRes, 0.0);
                std::vector<double> newSScaled(numConeRes, 0.0);
                for (size_t k : survGhostKs) newXScaled[k] = cleanScaledVal(rx[k]);
                for (size_t c = 0; c < numConeRes; ++c) {
                    newUScaled[c] = cleanScaledVal(ru[c]);
                    newSScaled[c] = cleanScaledVal(rs[c]);
                }
                const double newPrimary = ghostPrimaryCost.evaluate(newXScaled, newUScaled, newSScaled);
                const double primBudget = prePrimary * (1.0 + std::max(0.005, req.simplicity_tolerance)) + 1e-6;
                if (std::isfinite(newPrimary) && newPrimary <= primBudget) {
                    std::fill(xSol.begin(), xSol.end(), 0.0);
                    for (size_t k : survGhostKs) {
                        const double crafts = newXScaled[k] * candScale[k];
                        const double mach = crafts * candidates[k].craft_time_s;
                        const double maxFlow = crafts * candMaxPortAmt[k];
                        xSol[k] = (maxFlow <= kZeroEps && mach <= kZeroEps) ? 0.0 : crafts;
                    }
                    for (size_t c = 0; c < numConeRes; ++c) {
                        const double uVal = newUScaled[c] * resScale[c];
                        const double sVal = newSScaled[c] * resScale[c];
                        uSol[c] = (uVal <= 1e-12) ? 0.0 : uVal;
                        sSol[c] = (sVal <= 1e-12) ? 0.0 : sVal;
                    }
                    stripDustFlow(*this);
                }
            }
        }
    }

    // Reconcile final external source deficits across active recipes so no active input port
    // is ever left unwired due to threshold rounding between xSol and uSol.
    {
        std::vector<double> finalNetDeficit(numConeRes, 0.0);
        std::vector<double> activeGrossFlowByCone(numConeRes, 0.0);
        for (size_t c = 0; c < numConeRes; ++c) {
            finalNetDeficit[c] = demandByCone[c];
            activeGrossFlowByCone[c] = demandByCone[c];
        }
        for (size_t k = 0; k < numCands; ++k) {
            if (xSol[k] <= 0.0) continue;
            for (const auto& [resIdx, amt] : candidates[k].in_amounts) {
                const size_t slot = static_cast<size_t>(resToConeSlot[resIdx]);
                finalNetDeficit[slot] += amt * xSol[k];
                activeGrossFlowByCone[slot] += amt * xSol[k];
            }
            for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
                const size_t slot = static_cast<size_t>(resToConeSlot[resIdx]);
                finalNetDeficit[slot] -= amt * xSol[k];
                activeGrossFlowByCone[slot] += amt * xSol[k];
            }
        }
        for (size_t c = 0; c < numConeRes; ++c) {
            const double deficitDust = std::max(kZeroEps, 1e-7 * activeGrossFlowByCone[c]);
            if (hasExternalVar[c] && finalNetDeficit[c] > deficitDust &&
                uSol[c] < finalNetDeficit[c] - deficitDust) {
                uSol[c] = finalNetDeficit[c];
            } else if (uSol[c] > 0.0 && uSol[c] <= deficitDust && finalNetDeficit[c] <= deficitDust) {
                uSol[c] = 0.0;
            }
        }
    }

}

} // namespace generator_detail

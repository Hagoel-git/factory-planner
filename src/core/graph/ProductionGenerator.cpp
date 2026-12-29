#include "core/graph/ProductionGenerator.h"

#include <absl/log/log.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <functional>
#include <iomanip>
#include <limits>
#include <map>
#include <queue>
#include <set>
#include <sstream>

#include "core/data/NodeEvaluator.h"
#include "core/expr/UserMathExpr.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"
#include "core/graph/NodeLayout.h"
#include "core/graph/SubgraphView.h"
#include "ortools/linear_solver/linear_solver.h"

GeneratorResult::~GeneratorResult() = default;

namespace {

using operations_research::MPConstraint;
using operations_research::MPSolver;
using operations_research::MPSolverParameters;
using operations_research::MPVariable;

constexpr double kZeroEps = 1e-9;
constexpr double kScaledZeroEps = 1e-12;
constexpr double kExplicitAmbientRawScale = 0.02;
constexpr double kStrictExplicitAmbientRawScale = 0.3;
constexpr double kReadyIntermediateCappedScale = 0.01;
constexpr double kReadyIntermediateUnlimitedScale = 0.04;
constexpr double kNonExtractableRawPenalty = 500.0;
constexpr double kDisposalSinkBypWeight = 0.1;
constexpr size_t kMaxRecyclingRecipes = 2000;
constexpr size_t kMaxRecyclingRecipesLarge = 200;
constexpr size_t kMaxHop1PerByproductLarge = 6;
constexpr size_t kMaxActiveRecycleHops = 4;
constexpr size_t kMaxEnrichmentRecipes = 48;
constexpr size_t kMaxEnrichmentChainsPerRes = 4;
constexpr size_t kMaxEnrichmentRounds = 2;
constexpr size_t kUnconstrainedConeThreshold = 2500;
constexpr size_t kLargeConeAlternateBudget = 1600;
constexpr size_t kLargeConeSpineFanout = 6;
constexpr size_t kLargeConePerResFanout = 20;
constexpr size_t kMaxWysiwygIterations = 32;

uint64_t fnv1aHash64(std::string_view s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

inline bool isCancelled(const std::atomic<bool>* cancelFlag) {
    return cancelFlag != nullptr && cancelFlag->load(std::memory_order_relaxed);
}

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

std::unique_ptr<MPSolver> createGlopSolver(const char* name) {
    auto solver = std::make_unique<MPSolver>(name, MPSolver::GLOP_LINEAR_PROGRAMMING);
    solver->SuppressOutput();
    solver->SetSolverSpecificParametersAsString("preprocessor_zero_tolerance: 1e-14");
    return solver;
}

struct MilpSolverChoice {
    std::unique_ptr<MPSolver> solver;
    std::string backend_name;
    MPSolver::OptimizationProblemType type = MPSolver::HIGHS_MIXED_INTEGER_PROGRAMMING;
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
    bool safeNumerics = false) {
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
        auto solver = std::make_unique<MPSolver>(name, b.type);
        if (!solver) {
            continue;
        }
        solver->SuppressOutput();
        solver->SetTimeLimit(absl::Milliseconds(std::clamp(timeLimitMs, 50, 60000)));
        if (b.type == MPSolver::SCIP_MIXED_INTEGER_PROGRAMMING) {
            // Keep primal feasibility tight (prevents Big-M trickle flow), enforce wall-clock
            // timing, and on large/narrowed models disable quadratic/uninterruptible presolvers
            // and heavy sub-SCIP heuristics that can otherwise blow past limits/time.
            char feasBuf[32];
            char epsBuf[32];
            std::snprintf(feasBuf, sizeof(feasBuf), "%.1e", feasTol);
            std::snprintf(epsBuf, sizeof(epsBuf), "%.1e", std::min(1e-9, feasTol * 0.1));
            std::string scipParams =
                std::string("timing/clocktype = 2\nnumerics/feastol = ") + feasBuf +
                "\nnumerics/epsilon = " + epsBuf +
                (safeNumerics
                     ? "\nseparating/maxroundsroot = 0\nseparating/maxrounds = 0\n"
                     : "\nseparating/maxroundsroot = 3\nseparating/maxrounds = 2\n");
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
            solver->SetSolverSpecificParametersAsString(scipParams);
        }
        return MilpSolverChoice{std::move(solver), b.label, b.type};
    }
    return MilpSolverChoice{nullptr, "LP", MPSolver::GLOP_LINEAR_PROGRAMMING};
}

struct LinearCost {
    std::vector<double> x; // size = numCands (coefficients on scaled x̃_k)
    std::vector<double> u; // size = numConeRes (coefficients on scaled u'_c)
    std::vector<double> s; // size = numConeRes (coefficients on scaled s'_c)

    LinearCost() = default;
    LinearCost(size_t numCands, size_t numConeRes)
        : x(numCands, 0.0), u(numConeRes, 0.0), s(numConeRes, 0.0) {}

    bool empty() const {
        for (double v : x) if (v != 0.0) return false;
        for (double v : u) if (v != 0.0) return false;
        for (double v : s) if (v != 0.0) return false;
        return true;
    }

    double maxAbsCoeff() const {
        double m = 0.0;
        for (double v : x) if (std::isfinite(v)) m = std::max(m, std::abs(v));
        for (double v : u) if (std::isfinite(v)) m = std::max(m, std::abs(v));
        for (double v : s) if (std::isfinite(v)) m = std::max(m, std::abs(v));
        return m;
    }

    void addScaled(const LinearCost& other, double scale) {
        if (scale == 0.0) return;
        for (size_t i = 0; i < x.size() && i < other.x.size(); ++i) x[i] += other.x[i] * scale;
        for (size_t i = 0; i < u.size() && i < other.u.size(); ++i) u[i] += other.u[i] * scale;
        for (size_t i = 0; i < s.size() && i < other.s.size(); ++i) s[i] += other.s[i] * scale;
    }

    double evaluate(
        const std::vector<double>& xScaled,
        const std::vector<double>& uScaled,
        const std::vector<double>& sScaled) const {
        double sum = 0.0;
        for (size_t i = 0; i < x.size() && i < xScaled.size(); ++i) sum += x[i] * xScaled[i];
        for (size_t i = 0; i < u.size() && i < uScaled.size(); ++i) sum += u[i] * uScaled[i];
        for (size_t i = 0; i < s.size() && i < sScaled.size(); ++i) sum += s[i] * sScaled[i];
        return sum;
    }
};

thread_local const MPSolver* g_relaxedGlopSolver = nullptr;

MPSolver::ResultStatus solveGlopWithRetry(
    MPSolver& solver,
    bool allowFeasTolRelaxOnInfeasible = false,
    bool allowRetryOnSpuriousUnbounded = false,
    int64_t maxTotalMs = 0,
    bool forceFreshBasis = false,
    bool* outUsedRelaxedFeasTol = nullptr) {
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
    constexpr int64_t kInitialTimeLimitMs = 5000;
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

    applyBudgetLimit(kInitialTimeLimitMs);
    MPSolver::ResultStatus status;
    if (forceFreshBasis) {
        MPSolverParameters initFresh;
        initFresh.SetIntegerParam(MPSolverParameters::INCREMENTALITY, MPSolverParameters::INCREMENTALITY_OFF);
        status = solver.Solve(initFresh);
    } else {
        status = solver.Solve();
    }
    if (isTerminalStatus(status)) {
        return status;
    }
    if (isRetryableStatus(status) || status == MPSolver::NOT_SOLVED) {
        // Bound fresh and unpresolved / primal / unscaled retries under the shared deadline.
        if (!forceFreshBasis) {
            if (!applyBudgetLimit(kRetryTimeLimitMs)) return status;
            MPSolverParameters freshParams;
            freshParams.SetIntegerParam(MPSolverParameters::INCREMENTALITY, MPSolverParameters::INCREMENTALITY_OFF);
            status = solver.Solve(freshParams);
            if (isTerminalStatus(status)) {
                return status;
            }
        }
        MPSolverParameters freshParams;
        freshParams.SetIntegerParam(MPSolverParameters::INCREMENTALITY, MPSolverParameters::INCREMENTALITY_OFF);
        MPSolverParameters params;
        params.SetIntegerParam(MPSolverParameters::INCREMENTALITY, MPSolverParameters::INCREMENTALITY_OFF);
        params.SetIntegerParam(MPSolverParameters::PRESOLVE, MPSolverParameters::PRESOLVE_OFF);
        if (!applyBudgetLimit(kRetryTimeLimitMs)) return status;
        status = solver.Solve(params);
        if (isTerminalStatus(status)) {
            return status;
        }
        params.SetIntegerParam(MPSolverParameters::LP_ALGORITHM, MPSolverParameters::PRIMAL);
        if (!applyBudgetLimit(kRetryTimeLimitMs)) return status;
        status = solver.Solve(params);
        if (isTerminalStatus(status)) {
            return status;
        }
        MPSolverParameters noScaleParams;
        noScaleParams.SetIntegerParam(MPSolverParameters::INCREMENTALITY, MPSolverParameters::INCREMENTALITY_OFF);
        noScaleParams.SetIntegerParam(MPSolverParameters::PRESOLVE, MPSolverParameters::PRESOLVE_OFF);
        noScaleParams.SetIntegerParam(MPSolverParameters::SCALING, MPSolverParameters::SCALING_OFF);
        if (!applyBudgetLimit(kRetryTimeLimitMs)) return status;
        status = solver.Solve(noScaleParams);
        if (isTerminalStatus(status)) {
            return status;
        }
        noScaleParams.SetIntegerParam(MPSolverParameters::LP_ALGORITHM, MPSolverParameters::PRIMAL);
        if (!applyBudgetLimit(kRetryTimeLimitMs)) return status;
        status = solver.Solve(noScaleParams);
        if (isTerminalStatus(status)) {
            return status;
        }
        // Final fallback for giant multi-order-of-magnitude cones where GLOP finds a valid
        // simplex optimum whose absolute residual |Ax - b| is ~2e-6..1e-5 (relative ~1e-11)
        // just above GLOP's default 1e-6 absolute solution_feasibility_tolerance.
        // Defer restoring defaults until the next solveGlopWithRetry() call so OR-Tools
        // MPSolverInterface::sync_status_ stays valid while callers read solution_value().
        if (isRetryableStatus(status) || status == MPSolver::NOT_SOLVED) {
            solver.SetSolverSpecificParametersAsString(
                "preprocessor_zero_tolerance: 1e-14\n"
                "solution_feasibility_tolerance: 1e-4\n");
            g_relaxedGlopSolver = &solver;
            if (!applyBudgetLimit(kRetryTimeLimitMs)) return status;
            status = solver.Solve(freshParams);
            if (status != MPSolver::OPTIMAL) {
                if (!applyBudgetLimit(kRetryTimeLimitMs)) return status;
                status = solver.Solve(params);
            }
            if (status != MPSolver::OPTIMAL) {
                if (!applyBudgetLimit(kRetryTimeLimitMs)) return status;
                status = solver.Solve(noScaleParams);
            }
            if (status == MPSolver::OPTIMAL && outUsedRelaxedFeasTol != nullptr) {
                *outUsedRelaxedFeasTol = true;
            }
        }
    }
    return status;
}

struct StageLockHandle {
    MPConstraint* constraint = nullptr;
    double objective_val = 0.0;
    double max_abs_coeff = 1.0;
    std::vector<std::pair<MPVariable*, double>> fixed_zero_vars;

    void relax(double relTol, double absTol) const {
        if (constraint != nullptr && max_abs_coeff > 0.0) {
            const double scaledObj = objective_val / max_abs_coeff;
            const double scaledTol = std::max(absTol, relTol * std::abs(scaledObj));
            constraint->SetUB(scaledObj + scaledTol);
        }
        for (const auto& [var, prevUb] : fixed_zero_vars) {
            if (var != nullptr && var->ub() < prevUb) {
                var->SetUB(prevUb);
            }
        }
    }
};

using LpTerms = std::vector<std::pair<MPVariable*, double>>;

MPSolver::ResultStatus solveMinimizeStage(
    MPSolver& solver,
    const LpTerms& terms,
    double& outObjectiveVal,
    double* outMaxAbsCoeff = nullptr,
    bool allowFeasTolRelaxOnInfeasible = false,
    int64_t maxTotalMs = 0,
    bool forceFreshBasis = false,
    bool* outUsedRelaxedFeasTol = nullptr) {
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
        outUsedRelaxedFeasTol);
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

struct CapturedReducedCosts {
    std::vector<double> x;
    std::vector<double> u;
    std::vector<double> s;
    double obj_scale = 1.0;
    bool valid = false;
};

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
    // non-tiny, normalize the row so RHS == 1.0 while capping matrix coefficients at <= 1e7.
    const double invScale = (allNonNeg && upperBound > 1e-12)
        ? (1.0 / std::max(upperBound, maxAbs * 1e-7))
        : (1.0 / maxAbs);
    constexpr double kMinScaledRowCoeff = 1e-12;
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

std::vector<MPVariable*> collectZeroVariablesByReducedCost(
    const std::vector<MPVariable*>& xVars,
    const std::vector<MPVariable*>& uVars,
    const std::vector<MPVariable*>& sVars,
    double objScale) {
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
    const double rcTol = std::max(1e-9 * std::max(1.0, objScale), 1e-9 * std::max(1.0, maxAbsRc));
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
    for (MPVariable* v : xVars) collectZero(v);
    for (MPVariable* v : uVars) collectZero(v);
    for (MPVariable* v : sVars) collectZero(v);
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
    double objectiveVal) {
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
    // tight Stage 1 locks) while capping max row coefficient at <= 1e6.
    const double rowScale = (allPositiveNonNeg && objectiveVal > 1e-12 && objectiveVal < maxAbsCoeff)
        ? std::max(objectiveVal, maxAbsCoeff * 1e-6)
        : maxAbsCoeff;
    const double scaledObj = objectiveVal / rowScale;
    const double scaledTol = std::max(1e-11, 1e-8 * std::abs(scaledObj));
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
    return handle;
}

void sortUnique(std::vector<uint32_t>& vec) {
    std::sort(vec.begin(), vec.end());
    vec.erase(std::unique(vec.begin(), vec.end()), vec.end());
}

bool boolOrExprIsUnconditionallyTrue(const gamedata::BoolOrExpr& be) {
    if (!be.is_present) return true;
    if (be.is_literal) return be.literal_value;
    return expr::trimMathExpr(be.expr_src) == "true";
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

struct EvaluatedCandidate {
    uint32_t recipe_idx = 0;
    uint32_t machine_idx = 0;
    std::string machine_id;
    std::unordered_map<std::string, gamedata::ParamValue> params;
    double craft_time_s = 0.0;

    std::map<uint32_t, double> in_amounts;
    std::map<uint32_t, double> out_amounts;

    struct PortEntry {
        std::string slot_key;
        uint32_t res_idx = 0;
        bool is_input = true;
        double amount_per_craft = 0.0;
    };
    std::vector<PortEntry> ports;

    std::unordered_map<std::string, double> metric_per_craft;

    bool is_extractor = false;
    bool is_disposal = false;
    bool is_preferred_machine = false;
    bool is_alternate = false;
    double complexity_weight = 1.0; // Effective Profile/Machine complexity_weight (> 0)
    uint32_t variant_order = 0; // Monotonic deterministic tie-breaker for Pareto dominance
};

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
    auto matchMap = [&](const std::map<uint32_t, double>& mapA,
                        const std::map<uint32_t, double>& mapB) -> bool {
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

bool candidateDominates(
    const EvaluatedCandidate& a,
    const EvaluatedCandidate& b,
    const std::vector<std::string>& objectiveMetrics,
    const std::vector<LinearMetricInfo>& allLinearMetrics) {
    if (a.recipe_idx != b.recipe_idx) return false;
    double alpha = 1.0;
    if (!checkProportionalCandidateStoich(a, b, alpha)) return false;
    if (!a.is_preferred_machine && b.is_preferred_machine) return false;

    const double timeA = a.craft_time_s / alpha;
    const double timeB = b.craft_time_s;
    const double timeTol = 1e-9 * std::max(1.0, std::max(timeA, timeB));
    if (timeA > timeB + timeTol) return false;

    bool strictlyBetter = (timeA < timeB - timeTol) ||
                          (a.is_preferred_machine && !b.is_preferred_machine);

    auto getNormMetric = [](const EvaluatedCandidate& c, const std::string& mid, double div) -> double {
        auto it = c.metric_per_craft.find(mid);
        return (it != c.metric_per_craft.end() && std::isfinite(it->second))
            ? (std::max(0.0, it->second) / div)
            : 0.0;
    };

    for (const std::string& mid : objectiveMetrics) {
        const double valA = getNormMetric(a, mid, alpha);
        const double valB = getNormMetric(b, mid, 1.0);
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
    for (const auto& lm : allLinearMetrics) {
        const double valA = getNormMetric(a, lm.metric_id, alpha);
        const double valB = getNormMetric(b, lm.metric_id, 1.0);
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

// ============================================================================
// Pack-Generic Progression Tier Cap Detection & Auto-Enum Eligibility
// ============================================================================

struct ProgressionTierCap {
    std::string global_id;
    std::string attr_name; // e.g. "t" or "tier"
    double cap_value = std::numeric_limits<double>::infinity();
    std::unordered_set<std::string> option_keys;
    bool is_enum_global = false;
};

struct ParamTierCap {
    std::string attr_name;
    double cap_value = std::numeric_limits<double>::infinity();
};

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

} // namespace

bool isPackAutoTierEnumParam(
    const gamedata::GamePackage& pkg,
    const gamedata::ParameterDef& pdef,
    const gamedata::ResolvedGlobals& globals) {
    const auto caps = detectProgressionTierCaps(pkg, globals);
    return isAutoTierEnumParamWithCaps(pkg, pdef, caps);
}

// ============================================================================
// CatalogIncidenceIndex Implementation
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

        if (anyMachineHasExtraPorts) {
            for (const std::string& mid : rec.compatible_machine_ids) {
                auto mit = pkg.machine_index.find(mid);
                if (mit != pkg.machine_index.end() && machineHasExtraPorts[mit->second]) {
                    extraPortMachineRecipes[mit->second].push_back(rIdx);
                }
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
                for (const std::string& mid : rec.compatible_machine_ids) {
                    auto mit = pkg.machine_index.find(mid);
                    if (mit == pkg.machine_index.end()) continue;
                    const uint32_t mIdx = static_cast<uint32_t>(mit->second);
                    if (recMachHasNonEnergyExtraIn.find(packRecMachKey(rIdx, mIdx)) ==
                        recMachHasNonEnergyExtraIn.end()) {
                        recipeHasAnyZeroInMachine[rIdx] = 1;
                        if (gamedata::isMachineVisibleForRecipe(pkg, idx.m_visibility, globals, mid, rec.id)) {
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

    idx.m_buildTimeMs = absl::ToDoubleMilliseconds(absl::Now() - tStart);
    return idx;
}

bool CatalogIncidenceIndex::isNaturalRaw(std::string_view resId) const {
    auto it = m_resourceIdToIdx.find(std::string(resId));
    return (it != m_resourceIdToIdx.end()) && isNaturalRaw(it->second);
}

bool CatalogIncidenceIndex::isExplicitRaw(std::string_view resId) const {
    auto it = m_resourceIdToIdx.find(std::string(resId));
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

// ============================================================================
// ProductionGenerator::generate
// ============================================================================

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
    const absl::Time tTotalStart = absl::Now();
    GeneratorResult result;
    result.stats.index_time_ms = index.buildTimeMs();
    if (req.capture_cone_trace) {
        result.cone_trace.emplace();
    }

    auto objectiveLabel = [&]() -> std::string {
        switch (req.objective) {
            case GeneratorObjectiveKind::Balanced:           return "balanced";
            case GeneratorObjectiveKind::MinimizeRawInputs:  return "raw";
            case GeneratorObjectiveKind::MinimizeMachines:   return "machines";
            case GeneratorObjectiveKind::MinimizeNodes:      return "nodes";
            case GeneratorObjectiveKind::MinimizeMetric:     return "metric:" + req.objective_metric_id;
            case GeneratorObjectiveKind::MinimizeByproducts: return "byproducts";
            case GeneratorObjectiveKind::CustomWeighted:     return "custom";
        }
        return "unknown";
    };

    auto byproductLabel = [&]() -> const char* {
        switch (req.byproduct_policy) {
            case GeneratorByproductPolicy::AllowWithPenalty: return "allow";
            case GeneratorByproductPolicy::MinimizeStrict:   return "strict";
            case GeneratorByproductPolicy::ForbidExcess:     return "forbid";
        }
        return "unknown";
    };

    auto finalizeTiming = [&]() {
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
            if (!t.rate_expr.empty()) {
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

        std::ostringstream oss;
        oss << std::fixed << std::setprecision(2);
        oss << "ProductionGenerator: status=" << generatorStatusToString(result.status)
            << " pack=" << (pkg ? (pkg->game.id + "@" + pkg->game.data_version) : "<null>")
            << " mode=" << (req.auto_raw_inputs ? "auto_raw" : "strict")
            << " obj=" << objectiveLabel()
            << " byp=" << byproductLabel()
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
    };

    if (!pkg) {
        result.status = GeneratorStatus::InvalidRequest;
        result.error_message = "No game data package provided.";
        finalizeTiming();
        return result;
    }
    if (isCancelled(cancelFlag)) {
        result.status = GeneratorStatus::Cancelled;
        finalizeTiming();
        return result;
    }

    const size_t numRes = pkg->resources.size();
    const size_t numRec = pkg->recipes.size();
    const size_t numMach = pkg->machines.size();
    result.stats.total_pack_recipes = numRec;

    const gamedata::RateUnit displayUnit =
        req.display_rate_unit.value_or(pkg->units.default_rate);

    // ------------------------------------------------------------------------
    // 0. Validate Request, Resolve Targets, Inputs, and Blacklist
    // ------------------------------------------------------------------------
    if (req.objective == GeneratorObjectiveKind::MinimizeMetric) {
        if (req.objective_metric_id.empty() || !index.isLinearMetric(req.objective_metric_id)) {
            result.status = GeneratorStatus::InvalidRequest;
            result.error_message = req.objective_metric_id.empty()
                ? "MinimizeMetric objective requires a linear metric ID."
                : ("Metric '" + req.objective_metric_id +
                   "' is not a linear (per_machine/per_craft) metric and cannot be minimized.");
            finalizeTiming();
            return result;
        }
    } else if (req.objective == GeneratorObjectiveKind::CustomWeighted &&
               req.weights.metric_weight > 0.0 &&
               !req.objective_metric_id.empty() &&
               !index.isLinearMetric(req.objective_metric_id)) {
        result.status = GeneratorStatus::InvalidRequest;
        result.error_message = "Metric '" + req.objective_metric_id +
                               "' is not a linear (per_machine/per_craft) metric.";
        finalizeTiming();
        return result;
    }

    struct ResolvedTarget {
        uint32_t res_idx = 0;
        std::string res_id;
        double rate_per_s = 0.0;
        std::string single_rate_expr;
        gamedata::RateUnit single_rate_unit = gamedata::RateUnit::PerMinute;
        size_t spec_count = 0;
        GeneratorTargetMode mode = GeneratorTargetMode::Fixed;
    };

    std::unordered_map<uint32_t, size_t> targetSlotByRes;
    std::vector<ResolvedTarget> targets;
    std::vector<uint8_t> isTargetRes(numRes, 0);
    std::vector<uint8_t> isFixedTargetRes(numRes, 0);
    std::vector<uint8_t> isCoProductTargetRes(numRes, 0);

    for (const auto& tspec : req.targets) {
        const std::string resolvedId = pkg->resolveResourceId(tspec.resource_id);
        auto it = index.m_resourceIdToIdx.find(resolvedId);
        if (it == index.m_resourceIdToIdx.end()) {
            result.status = GeneratorStatus::InvalidRequest;
            result.error_message = "Unknown target resource: '" + tspec.resource_id + "'.";
            finalizeTiming();
            return result;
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
                return result;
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

    size_t fixedTargetCount = 0;
    size_t coProductTargetCount = 0;
    for (const auto& t : targets) {
        if (t.mode == GeneratorTargetMode::Fixed) ++fixedTargetCount;
        else ++coProductTargetCount;
    }
    const bool hasCoProductTargets = (coProductTargetCount > 0);

    if (targets.empty()) {
        result.status = GeneratorStatus::InvalidRequest;
        result.error_message = "At least one desired output target with a positive rate is required.";
        finalizeTiming();
        return result;
    }

    std::sort(targets.begin(), targets.end(), [](const ResolvedTarget& a, const ResolvedTarget& b) {
        return a.res_idx < b.res_idx;
    });

    // Blacklist bitmasks
    std::vector<uint8_t> blacklistedRecipes(numRec, 0);
    std::vector<uint8_t> blacklistedMachines(numMach, 0);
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

    // Effective available inputs I (populated after checkRecipeEligibility so auto_raw_inputs
    // respects active picker_filters and machine/recipe blacklists on extractor-backed raws).
    std::vector<uint8_t> availInput(numRes, 0);
    std::vector<uint8_t> inputUnlimited(numRes, 0);
    std::vector<uint8_t> disabledInput(numRes, 0);
    std::vector<double> inputCap(numRes, 0.0);
    std::vector<std::optional<double>> inputCustomWeight(numRes);
    std::vector<const GeneratorInputSpec*> userInputSpec(numRes, nullptr);

    // Preferred machine lookup
    std::unordered_map<std::string, size_t> preferredMachineRank;
    preferredMachineRank.reserve(preferredMachines.size());
    for (size_t i = 0; i < preferredMachines.size(); ++i) {
        preferredMachineRank.emplace(preferredMachines[i], i);
    }

    // Lazy recipe eligibility cache (avoids evaluating picker_filters on untouched 200k recipes)
    enum class RecipeRejectReason : uint8_t {
        Unknown = 0,
        Allowed,
        VisibilityHidden,
        BlacklistedRecipe,
        BlacklistedMachines,
        NoVisibleMachine,
        PickerFilter
    };
    std::vector<RecipeRejectReason> recipeStatusCache(numRec, RecipeRejectReason::Unknown);
    std::unordered_map<uint32_t, std::string> recipeFilterBlockLabel;

    auto checkRecipeEligibility = [&](uint32_t rIdx) -> RecipeRejectReason {
        RecipeRejectReason& cached = recipeStatusCache[rIdx];
        if (cached != RecipeRejectReason::Unknown) {
            return cached;
        }
        const gamedata::Recipe& rec = pkg->recipes[rIdx];
        if (!index.m_visibility.isRecipeVisible(rIdx)) {
            cached = RecipeRejectReason::VisibilityHidden;
            return cached;
        }
        if (blacklistedRecipes[rIdx]) {
            cached = RecipeRejectReason::BlacklistedRecipe;
            return cached;
        }
        bool anyVisibleMachine = false;
        bool anyNonBlacklistedVisibleMachine = false;
        for (const std::string& mid : rec.compatible_machine_ids) {
            if (!gamedata::isMachineVisibleForRecipe(*pkg, index.m_visibility, globals, mid, rec.id)) {
                continue;
            }
            anyVisibleMachine = true;
            auto mit = pkg->machine_index.find(mid);
            if (mit != pkg->machine_index.end() && !blacklistedMachines[mit->second]) {
                anyNonBlacklistedVisibleMachine = true;
                break;
            }
        }
        if (!anyVisibleMachine) {
            cached = RecipeRejectReason::NoVisibleMachine;
            return cached;
        }
        if (!anyNonBlacklistedVisibleMachine) {
            cached = RecipeRejectReason::BlacklistedMachines;
            return cached;
        }
        if (!req.picker_filters.empty()) {
            std::string blockLabel;
            if (!evalRecipePickerFilters(*pkg, rec, req.picker_filters, globals, &blockLabel)) {
                recipeFilterBlockLabel[rIdx] = std::move(blockLabel);
                cached = RecipeRejectReason::PickerFilter;
                return cached;
            }
        }
        cached = RecipeRejectReason::Allowed;
        return cached;
    };

    auto isRecipeAllowed = [&](uint32_t rIdx) -> bool {
        return checkRecipeEligibility(rIdx) == RecipeRejectReason::Allowed;
    };

    auto hasAllowedZeroInputExtractorMachine = [&](uint32_t extIdx) -> bool {
        if (!isRecipeAllowed(extIdx)) return false;
        const auto& extMachs = index.m_extractorMachines[extIdx];
        if (extMachs.empty()) return false;
        const std::string& recId = pkg->recipes[extIdx].id;
        for (uint32_t mIdx : extMachs) {
            if (blacklistedMachines[mIdx]) continue;
            if (gamedata::isMachineVisibleForRecipe(
                    *pkg, index.m_visibility, globals, pkg->machines[mIdx].id, recId)) {
                return true;
            }
        }
        return false;
    };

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
        return result;
    }

    auto isExtractorAllowedFor = [&](uint32_t rIdx, uint32_t resIdx) -> bool {
        if (!req.include_extractor_nodes) return false;
        if (disabledInput[resIdx]) return false;
        if (!availInput[resIdx] && !(req.auto_raw_inputs && isTargetRes[resIdx])) return false;
        return isRecipeAllowed(rIdx);
    };

    // Helper: resource unit normalization weight
    auto resourceNormWeight = [&](uint32_t resIdx) -> double {
        if (!req.weights.normalize_resource_kinds) {
            return 1.0;
        }
        return 1.0 / std::max(1.0, index.resourceUnitScale(resIdx));
    };

    // An "orphan non-extractable raw input" is a resource classified as natural raw solely
    // because no recipe in the pack produces it (zero producers, zero extractors) in a pack
    // that DOES have extractors (e.g. GTNH Plastic Fuel Can, Ruthenium Turbine Blade),
    // when granted implicitly by auto_raw_inputs rather than explicitly listed by the user.
    auto isOrphanNonExtractableRaw = [&](uint32_t resIdx) -> bool {
        if (!req.auto_raw_inputs) return false;
        if (!index.packHasExtractors()) return false;
        if (!index.isNaturalRaw(resIdx)) return false;
        if (index.isExplicitRaw(resIdx)) return false;
        if (!index.extractorsOf(resIdx).empty()) return false;
        if (inputCustomWeight[resIdx].has_value()) return false;
        if (userInputSpec[resIdx] != nullptr && userInputSpec[resIdx]->enabled &&
            !userInputSpec[resIdx]->auto_added_raw) {
            return false;
        }
        return true;
    };

    std::vector<uint8_t> forbidExcessRes(numRes, 0);
    for (const std::string& rid : req.forbid_excess_resources) {
        auto it = index.m_resourceIdToIdx.find(pkg->resolveResourceId(rid));
        if (it != index.m_resourceIdToIdx.end()) {
            forbidExcessRes[it->second] = 1;
        }
    }
    auto isExcessForbiddenForRes = [&](uint32_t resIdx) -> bool {
        return (req.byproduct_policy == GeneratorByproductPolicy::ForbidExcess) ||
               (resIdx < forbidExcessRes.size() && forbidExcessRes[resIdx] != 0);
    };

    // Helper: external input cost weight.
    // When applyPriority is false (used for Stage 0b Balanced calibration anchor), Abundant/
    // Scarce/Precious stay at 1.0x so priority shifts never cancel out on single-input lines,
    // while Free (0.0x) remains 0.0 so a Free-only factory minimizes machines + power directly.
    auto inputCostWeight = [&](uint32_t resIdx, bool applyPriority = true) -> double {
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
    };

    // Helper: world-extraction raw cost weight for catalyzed world extractors (in: [] + non-energy
    // extra_ports inputs). Preserves full raw parity with pure extractors and natural raws without
    // applying ready-intermediate discounts in Auto-Raw mode.
    auto worldExtractorOutputWeight = [&](uint32_t resIdx, bool applyPriority = true) -> double {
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
    };

    // ------------------------------------------------------------------------
    // 1. Stage B — Bidirectional Pruning (Backward BFS -> Dead-End -> Byproduct)
    // ------------------------------------------------------------------------
    const absl::Time tPruneStart = absl::Now();

    auto hasExternalSupply = [&](uint32_t resIdx) -> bool {
        return !isCoProductTargetRes[resIdx] &&
               availInput[resIdx] && (inputUnlimited[resIdx] || inputCap[resIdx] > kZeroEps);
    };

    // Per-request extra_port incidence overlay when `req.default_param_overrides` toggles
    // conditional extra_ports (e.g. Eye of Harmony `eoh_time_dilation_tier=t1` enabling
    // `eoh_failure_spacetime` or `astral_arrays > 0` swapping H/He for Raw Star Matter).
    // Zero cost when `req.default_param_overrides` is empty.
    std::unordered_map<uint32_t, std::vector<CatalogIncidenceIndex::ExtraPortIncidence>> overrideRecipeExtraPorts;
    std::unordered_map<uint32_t, std::vector<uint32_t>> overrideProducersOf;
    std::vector<uint8_t> overrideRecHasExtraIn;
    std::vector<uint8_t> overrideRecHasExtraOut;
    std::vector<uint8_t> overrideMachOverridden;
    if (!req.default_param_overrides.empty()) {
        std::vector<uint32_t> affectedMachines;
        for (size_t mi = 0; mi < numMach; ++mi) {
            if (blacklistedMachines[mi]) continue;
            const gamedata::Profile* prof = pkg->findProfile(pkg->machines[mi].profile);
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

            std::vector<std::vector<uint32_t>> machRecipes(numMach);
            for (size_t r = 0; r < numRec; ++r) {
                if (blacklistedRecipes[r] || !index.m_visibility.isRecipeVisible(static_cast<uint32_t>(r))) continue;
                for (const std::string& mid : pkg->recipes[r].compatible_machine_ids) {
                    auto mit = pkg->machine_index.find(mid);
                    if (mit != pkg->machine_index.end() && overrideMachOverridden[mit->second]) {
                        machRecipes[mit->second].push_back(static_cast<uint32_t>(r));
                    }
                }
            }

            std::unordered_map<uint32_t, std::vector<CatalogIncidenceIndex::ExtraPortIncidence>> newMachEntriesByRec;
            std::unordered_map<uint32_t, std::vector<uint32_t>> addedProducersByRes;
            std::unordered_set<uint32_t> touchedRecs;

            for (uint32_t mIdx : affectedMachines) {
                if (machRecipes[mIdx].empty()) continue;
                for (uint32_t rIdx : machRecipes[mIdx]) touchedRecs.insert(rIdx);
                gamedata::evaluateMachineExtraPortsBatch(
                    *pkg,
                    pkg->machines[mIdx],
                    machRecipes[mIdx],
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
                    overrideRecipeExtraPorts[rIdx] = std::move(merged);
                }
                for (auto& [resIdx, extraProds] : addedProducersByRes) {
                    std::vector<uint32_t> merged = index.m_producersOf[resIdx];
                    merged.insert(merged.end(), extraProds.begin(), extraProds.end());
                    sortUnique(merged);
                    overrideProducersOf[resIdx] = std::move(merged);
                }
            }
        }
    }

    auto getRecipeExtraPorts = [&](uint32_t rIdx) -> const std::vector<CatalogIncidenceIndex::ExtraPortIncidence>& {
        if (!overrideRecipeExtraPorts.empty()) {
            if (auto it = overrideRecipeExtraPorts.find(rIdx); it != overrideRecipeExtraPorts.end()) {
                return it->second;
            }
        }
        return index.m_recipeExtraPorts[rIdx];
    };
    auto getProducersOf = [&](uint32_t resIdx) -> const std::vector<uint32_t>& {
        if (!overrideProducersOf.empty()) {
            if (auto it = overrideProducersOf.find(resIdx); it != overrideProducersOf.end()) {
                return it->second;
            }
        }
        return index.m_producersOf[resIdx];
    };
    auto recipeHasAnyExtraIn = [&](uint32_t rIdx) -> bool {
        if (!overrideRecipeExtraPorts.empty() && overrideRecipeExtraPorts.count(rIdx) > 0) {
            return overrideRecHasExtraIn[rIdx] != 0;
        }
        return index.m_recipeHasAnyExtraInput[rIdx] != 0;
    };
    auto recipeHasAnyExtraOut = [&](uint32_t rIdx) -> bool {
        if (!overrideRecipeExtraPorts.empty() && overrideRecipeExtraPorts.count(rIdx) > 0) {
            return overrideRecHasExtraOut[rIdx] != 0;
        }
        return index.m_recipeHasAnyExtraOutput[rIdx] != 0;
    };
    // Block zero-static-input world extractors (e.g. Crop Farms, Ore Drills) in Strict mode
    // so ambient fluids cannot conjure unlisted raw resources, EXCEPT when the user explicitly
    // enabled an extra-port output via `default_param_overrides` (e.g. Eye of Harmony failed
    // spacetime craft) or when the recipe directly produces a target from non-ambient listed
    // extra-port inputs (e.g. Mindustry Erekir Reinforced Pump consuming Hydrogen for Slag).
    auto isBlockedStrictWorldExtractor = [&](uint32_t rIdx) -> bool {
        if (req.auto_raw_inputs || req.include_extractor_nodes) return false;
        if (rIdx >= index.m_isStrictWorldExtractor.size() || index.m_isStrictWorldExtractor[rIdx] == 0) {
            return false;
        }
        if (!overrideRecipeExtraPorts.empty() && overrideRecipeExtraPorts.count(rIdx) > 0 &&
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
    };

    std::vector<uint8_t> inBackRes(numRes, 0);
    std::vector<uint8_t> inBackRec(numRec, 0);
    std::vector<uint32_t> backConeResources;
    std::vector<uint32_t> backConeRecipes;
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
    bool largeConeMode = false;
    while (!bfsQueue.empty()) {
        if (isCancelled(cancelFlag)) {
            result.status = GeneratorStatus::Cancelled;
            finalizeTiming();
            return result;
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

    // Precompute which machines declare resource_param on extra_ports (for Stage C collectUi fast path)
    std::vector<uint8_t> machineHasExtraResourceParam(numMach, 0);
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

    // Check whether all allowed machines of rIdx require an active non-energy (or any, when
    // !ignoreRateInvariant) extra-port input that is currently unavailable according to `resAvailFn`.
    // Uses default-evaluated (or param-override-evaluated) extra_ports plus unconditional profile extra_ports.
    auto allMachinesBlockedByExtraInputsPred = [&](uint32_t rIdx,
                                                   const auto& resAvailFn,
                                                   std::vector<uint32_t>* outMissingExtra,
                                                   bool ignoreRateInvariant = true) -> bool {
        if (!recipeHasAnyExtraIn(rIdx)) return false;
        const gamedata::Recipe& rec = pkg->recipes[rIdx];
        const auto& eps = getRecipeExtraPorts(rIdx);
        bool anyMachineSurvives = false;
        std::vector<uint32_t> localMissing;
        for (const std::string& mid : rec.compatible_machine_ids) {
            if (!gamedata::isMachineVisibleForRecipe(*pkg, index.m_visibility, globals, mid, rec.id)) {
                continue;
            }
            auto mit = pkg->machine_index.find(mid);
            if (mit == pkg->machine_index.end() || blacklistedMachines[mit->second]) {
                continue;
            }
            const uint32_t mIdx = static_cast<uint32_t>(mit->second);
            const gamedata::Profile* prof = pkg->findProfile(pkg->machines[mIdx].profile);
            if (prof == nullptr || prof->extra_ports.empty()) {
                anyMachineSurvives = true;
                break;
            }
            bool machineBlocked = false;
            // 1. Check default-evaluated active extra_port inputs for FIXED-resource extra_ports
            //    (handles conditional defaults such as GTNH Crop Manager hydration water and
            //    Eye of Harmony H/He). Skip resource_param extra_ports here because Step 2 below
            //    checks whether ANY candidate resource of the resource_param is available.
            for (const auto& ep : eps) {
                if (!ep.is_input || !ep.from_default_eval || ep.machine_idx != mIdx) continue;
                if (ignoreRateInvariant && index.isRateInvariant(ep.res_idx)) continue;
                bool isFixedExtraPort = false;
                for (const auto& epDef : prof->extra_ports) {
                    if (epDef.dir == "out" || !epDef.resource.has_value()) continue;
                    auto rit = index.m_resourceIdToIdx.find(*epDef.resource);
                    if (rit != index.m_resourceIdToIdx.end() && rit->second == ep.res_idx) {
                        isFixedExtraPort = true;
                        break;
                    }
                }
                if (!isFixedExtraPort) continue;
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
                for (const auto& epDef : prof->extra_ports) {
                    if (epDef.dir == "out") continue;
                    if (!boolOrExprIsUnconditionallyTrue(epDef.enabled)) continue;
                    if (epDef.resource.has_value()) {
                        auto rit = index.m_resourceIdToIdx.find(*epDef.resource);
                        if (rit != index.m_resourceIdToIdx.end() &&
                            !(ignoreRateInvariant && index.isRateInvariant(rit->second)) &&
                            !resAvailFn(rit->second)) {
                            machineBlocked = true;
                            if (outMissingExtra != nullptr) {
                                localMissing.push_back(rit->second);
                            }
                            break;
                        }
                    } else if (epDef.resource_param.has_value()) {
                        const gamedata::ParameterDef* pdef = pkg->findParameter(*epDef.resource_param);
                        if (pdef != nullptr && !pdef->allow_none && !pdef->candidate_resources.empty()) {
                            bool anyCandProd = false;
                            for (const std::string& cid : pdef->candidate_resources) {
                                auto rit = index.m_resourceIdToIdx.find(cid);
                                if (rit != index.m_resourceIdToIdx.end() &&
                                    ((ignoreRateInvariant && index.isRateInvariant(rit->second)) ||
                                     resAvailFn(rit->second))) {
                                    anyCandProd = true;
                                    break;
                                }
                            }
                            if (!anyCandProd) {
                                machineBlocked = true;
                                if (outMissingExtra != nullptr) {
                                    for (const std::string& cid : pdef->candidate_resources) {
                                        auto rit = index.m_resourceIdToIdx.find(cid);
                                        if (rit != index.m_resourceIdToIdx.end()) {
                                            localMissing.push_back(rit->second);
                                        }
                                    }
                                }
                                break;
                            }
                        }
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
    };

    // In Strict mode (!req.auto_raw_inputs), every recipe must be bootstrapped from listed inputs.
    // Returns true if rIdx consumes at least one mandatory static/param input or requires an active
    // non-energy extra_port input on every allowed machine (so zero-input freebies like Solar Panel,
    // Geothermal Generator, or Botania Daybloom cannot fire out of thin air in Strict mode).
    auto recipeHasBootstrapInputForStrict = [&](uint32_t rIdx) -> bool {
        if (!index.m_recipeMandatoryInputs[rIdx].empty()) return true;
        for (const auto& grp : index.m_recipeParamInputGroups[rIdx]) {
            if (!grp.allow_none && !grp.candidate_res_indices.empty()) return true;
        }
        if (!recipeHasAnyExtraIn(rIdx)) return false;
        // True iff every allowed machine has at least one active non-energy extra_port input
        const auto neverAvail = [](uint32_t) { return false; };
        return allMachinesBlockedByExtraInputsPred(rIdx, neverAvail, nullptr, /*ignoreRateInvariant=*/true);
    };

    // Static port amount lookup for rare driven-catalytic-cycle stoichiometry checks.
    auto staticPortInOutAmt = [&](uint32_t rIdx, uint32_t resIdx, double& inAmt, double& outAmt) {
        inAmt = 0.0;
        outAmt = 0.0;
        const gamedata::Recipe& rec = pkg->recipes[rIdx];
        const std::string& targetId = pkg->resources[resIdx].id;
        for (const auto& p : rec.in) {
            if (p.res.has_value() && *p.res == targetId) {
                const double a = p.amount * p.chance;
                if (std::isfinite(a) && a > 0.0) inAmt += a;
            }
        }
        for (const auto& p : rec.out) {
            if (p.res.has_value() && *p.res == targetId) {
                const double a = p.amount * p.chance;
                if (std::isfinite(a) && a > 0.0) outAmt += a;
            }
        }
    };

    // Strict-mode matter-duplication guard: for a recipe with a strictly net-positive self-loop
    // resource `s` (outAmt > inAmt > 0, e.g. Kovarex `40 U-235 + 2 U-238 -> 41 U-235 + 1 U-238`
    // vs Botania Mana Conjuration `1 Coal + 2100 Mana -> 2 Coal`), require `s` to already be
    // reached in Strict mode UNLESS the recipe directly consumes a user-listed Strict input
    // (preserving Kovarex from listed U-238 while blocking unlisted matter-duplication exploits
    // fueled by derived Mana).
    auto strictNeedsSeedForNetPosSelfLoop = [&](uint32_t rIdx) -> bool {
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
    };

    // Strict-mode passive zero-energy regenerator guard (e.g. Solar Tower heating Cold Solar Salt
    // -> Hot Solar Salt with zero external reagents, zero byproducts, and zero power consumption):
    // blocks unlisted passive ambient-energy collectors from bootstrapping zero-input islands in
    // Strict catalytic cycle discovery while preserving real chemical/cell/powered regenerators.
    const std::optional<std::string> powerMetricIdForStrict = index.primaryPowerMetricId();
    std::unordered_map<uint32_t, bool> passiveRegenCache;
    auto isPassiveZeroEnergyRegenerator = [&](uint32_t rIdx) -> bool {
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
        for (const std::string& mid : rec.compatible_machine_ids) {
            if (!gamedata::isMachineVisibleForRecipe(*pkg, index.m_visibility, globals, mid, rec.id)) {
                continue;
            }
            auto mit = pkg->machine_index.find(mid);
            if (mit == pkg->machine_index.end() || blacklistedMachines[mit->second]) {
                continue;
            }
            anyVisibleMachine = true;
            const gamedata::NodeEval ne = gamedata::evaluateNode(
                *pkg, mid, rec.id, req.default_param_overrides, globals, {}, /*collectUi=*/false, /*linearMetricsOnly=*/true);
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
    };

    // Kind-level normalization weight (1 / kindUnitScale), immune to per-resource median skew
    // (e.g. a fluid appearing in bulk heat-exchanger recipes having a 500k L per-resource median).
    auto kindNormWeight = [&](uint32_t resIdx) -> double {
        if (resIdx >= pkg->resources.size()) return 1.0;
        const double s = index.kindUnitScale(pkg->resources[resIdx].kind);
        return (s > kZeroEps && std::isfinite(s)) ? (1.0 / s) : 1.0;
    };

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

    auto summarizeRecipeExtraInputs = [&](uint32_t rIdx,
                                          const std::vector<uint32_t>* distsOpt) -> RecipeExtraInputSummary {
        RecipeExtraInputSummary best;
        if (!recipeHasAnyExtraIn(rIdx)) return best;

        const gamedata::Recipe& rec = pkg->recipes[rIdx];
        const auto& eps = getRecipeExtraPorts(rIdx);
        if (eps.empty()) return best;

        struct MachAccum {
            uint32_t m_idx = 0;
            RecipeExtraInputSummary sum;
        };
        std::vector<MachAccum> perMach;
        perMach.reserve(4);

        for (const auto& ep : eps) {
            if (!ep.is_input || !ep.from_default_eval) continue;
            if (blacklistedMachines[ep.machine_idx]) continue;
            if (index.isRateInvariant(ep.res_idx)) continue;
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
                        *pkg, index.m_visibility, globals, pkg->machines[ep.machine_idx].id, rec.id)) {
                    continue;
                }
                perMach.push_back(MachAccum{ep.machine_idx, RecipeExtraInputSummary{}});
                acc = &perMach.back();
            }

            const double w = ep.amount_per_craft * resourceNormWeight(ep.res_idx);
            acc->sum.total_in_norm += w;
            acc->sum.total_in_kind_norm += ep.amount_per_craft * kindNormWeight(ep.res_idx);
            ++acc->sum.in_count;
            if (w > acc->sum.best_in_mass) {
                acc->sum.best_in_mass = w;
                acc->sum.primary_in = ep.res_idx;
            }
            if (distsOpt != nullptr && ep.res_idx < distsOpt->size() &&
                (*distsOpt)[ep.res_idx] < std::numeric_limits<uint32_t>::max()) {
                acc->sum.sum_dist += (*distsOpt)[ep.res_idx];
            }
            if (index.isNaturalRaw(ep.res_idx) && !index.isExplicitRaw(ep.res_idx) &&
                index.packHasExtractors() && index.extractorsOf(ep.res_idx).empty()) {
                acc->sum.non_ext_raw = 1;
            }
        }
        if (perMach.empty()) return best;

        // If any visible non-blacklisted compatible machine runs this recipe with zero active
        // non-energy extra inputs, extra inputs are optional rather than inherent to the recipe.
        for (const std::string& mid : rec.compatible_machine_ids) {
            auto mit = pkg->machine_index.find(mid);
            if (mit == pkg->machine_index.end()) continue;
            const uint32_t mIdx = static_cast<uint32_t>(mit->second);
            if (blacklistedMachines[mIdx]) continue;
            if (!gamedata::isMachineVisibleForRecipe(*pkg, index.m_visibility, globals, mid, rec.id)) {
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
    };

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
    constexpr uint32_t kInfDist = std::numeric_limits<uint32_t>::max();
    struct ForwardBfsResult {
        std::vector<uint32_t> resDist;
        std::vector<uint32_t> recMaxInDist;
        std::vector<uint8_t> recReachable;
        uint32_t maxTargetDist = 0;
        size_t unreachedTargets = 0;
        bool cancelled = false;
    };

    auto runForwardReachabilityBfs = [&](const std::vector<uint8_t>& seedSupplied,
                                         const std::vector<uint8_t>* excludedRecs,
                                         uint32_t depthSlack,
                                         bool recordTrace) -> ForwardBfsResult {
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
                const std::string& recId = pkg->recipes[rIdx].id;
                for (const auto& ep : getRecipeExtraPorts(rIdx)) {
                    if (ep.is_input || blacklistedMachines[ep.machine_idx]) continue;
                    if (gamedata::isMachineVisibleForRecipe(
                            *pkg, index.m_visibility, globals, pkg->machines[ep.machine_idx].id, recId)) {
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
                if (allMachinesBlockedByExtraInputsPred(rIdx, resReachedFn, &missingExtra, /*ignoreRateInvariant=*/true)) {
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
                        if (allMachinesBlockedByExtraInputsPred(rIdx, resReachedFn, &missingExtra, /*ignoreRateInvariant=*/true)) {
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
                        if (allMachinesBlockedByExtraInputsPred(rIdx, resReachedFn, &missingExtra, /*ignoreRateInvariant=*/true)) {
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
                if (allMachinesBlockedByExtraInputsPred(r1, resReachedFn, nullptr, /*ignoreRateInvariant=*/true)) {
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
                    if (midRes == catRes || out.resDist[midRes] != kInfDist || index.isRateInvariant(midRes)) {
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
                        if (!req.auto_raw_inputs && isPassiveZeroEnergyRegenerator(r2)) continue;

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
                        if (allMachinesBlockedByExtraInputsPred(r2, reachedWithMid, nullptr, /*ignoreRateInvariant=*/true)) {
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
                        if (mid1 == catRes || out.resDist[mid1] != kInfDist || index.isRateInvariant(mid1)) continue;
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
                            if (!req.auto_raw_inputs && isPassiveZeroEnergyRegenerator(r2)) continue;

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
                            if (allMachinesBlockedByExtraInputsPred(r2, reachedWithMid1, nullptr, /*ignoreRateInvariant=*/true)) {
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
                                    if (!req.auto_raw_inputs && isPassiveZeroEnergyRegenerator(r3)) continue;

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
                                    if (allMachinesBlockedByExtraInputsPred(r3, reachedWithMid2, nullptr, /*ignoreRateInvariant=*/true)) {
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
    };

    // Outputs populated by the winning widening tier (1 tier for normal cones; up to 3 for largeConeMode)
    struct LargeConeTierConfig {
        size_t spineFanout = kLargeConeSpineFanout;
        size_t perResFanout = kLargeConePerResFanout;
        size_t altBudget = kLargeConeAlternateBudget;
        uint32_t depthSlack = 4;
        uint32_t altDistSlack = 0; // Phase B allows producers with maxInDist <= myD + altDistSlack
    };
    static constexpr LargeConeTierConfig kLargeConeTiers[] = {
        {kLargeConeSpineFanout, kLargeConePerResFanout, kLargeConeAlternateBudget, 4, 1},
        {12, 48, 4000, kInfDist, 2},
        {32, 128, 10000, kInfDist, 3},
    };
    const size_t maxWidenTiers = largeConeMode ? 3 : 1;

    std::vector<uint8_t> seedAllSupplied(numRes, 0);
    std::vector<uint8_t> seedExtractableSupplied(numRes, 0);
    std::vector<uint8_t> seedUnlimitedSupplied(numRes, 0);
    bool hasAnyFiniteInputCap = false;
    bool hasAnyOrphanSeed = false;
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

    std::vector<uint8_t> excludedLargeConeRecipes(numRec, 0);
    size_t totalBlockedEvalPruned = 0;
    bool priorTierFailedInLp = false;
    std::unordered_map<uint32_t, std::vector<EvaluatedCandidate>> stableEvalCache;

    // Precompute progression tier caps, objective-active linear metrics, and per-profile
    // Pareto (Auto) enum expansion descriptors once per generate() call.
    const std::vector<ProgressionTierCap> progressionTierCaps =
        detectProgressionTierCaps(*pkg, globals);

    const std::optional<std::string> balancedPowerMetricId =
        (req.objective == GeneratorObjectiveKind::Balanced)
            ? index.primaryPowerMetricId()
            : std::nullopt;

    std::vector<std::string> objectiveMetrics;
    if (!req.objective_metric_id.empty() &&
        (req.objective == GeneratorObjectiveKind::MinimizeMetric ||
         (req.objective == GeneratorObjectiveKind::CustomWeighted && req.weights.metric_weight > 0.0))) {
        objectiveMetrics.push_back(req.objective_metric_id);
    } else if (balancedPowerMetricId.has_value()) {
        // Keep the full (craft_time, power) Pareto frontier alive during Stage C pruning so
        // lower-power machine tiers (e.g. LV/MV/HV) are not dominated away by faster overclocked tiers.
        objectiveMetrics.push_back(*balancedPowerMetricId);
    }

    struct ProfileAutoEnumParam {
        std::string param_id;
        const gamedata::ParameterDef* pdef = nullptr;
        const gamedata::OptionSet* oset = nullptr;
        std::optional<ParamTierCap> tier_cap;
    };
    std::unordered_map<std::string, std::vector<ProfileAutoEnumParam>> profAutoEnumParams;
    std::unordered_map<std::string, bool> profHasCondPorts;
    profAutoEnumParams.reserve(pkg->profiles.size());
    profHasCondPorts.reserve(pkg->profiles.size());
    for (const auto& prof : pkg->profiles) {
        const bool condPorts =
            !boolOrExprIsUnconditionallyTrue(prof.port_enabled) ||
            !boolOrExprIsUnconditionallyTrue(prof.input_enabled) ||
            !boolOrExprIsUnconditionallyTrue(prof.output_enabled);
        profHasCondPorts.emplace(prof.id, condPorts);

        std::vector<ProfileAutoEnumParam> list;
        for (const std::string& pid : prof.params) {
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

            list.push_back(ProfileAutoEnumParam{
                pid,
                pdef,
                oset,
                matchParamTierCap(*pdef, oset, progressionTierCaps)
            });
        }
        if (!list.empty()) {
            profAutoEnumParams.emplace(prof.id, std::move(list));
        }
    }

    std::vector<uint32_t> finalConeRecipes;
    std::vector<uint8_t> aliveRec(numRec, 0);
    std::vector<uint8_t> producible(numRes, 0);
    std::vector<uint8_t> inConeRes(numRes, 0);
    std::vector<EvaluatedCandidate> candidates;
    std::vector<uint32_t> coneResources;
    std::vector<int32_t> resToConeSlot(numRes, -1);
    std::vector<double> demandByCone;
    std::vector<std::vector<size_t>> extractorsByCone;
    std::vector<uint8_t> hasExternalVar;
    std::vector<double> candScale;
    std::vector<double> resScale;
    std::vector<std::vector<std::pair<size_t, double>>> rowNetTerms;
    std::unique_ptr<MPSolver> solver;
    std::vector<MPVariable*> xVars;
    std::unordered_set<uint32_t> strictPerpetualBanRecs;
    std::vector<MPVariable*> uVars;
    std::vector<MPVariable*> sVars;
    std::vector<MPConstraint*> finiteExtCapRows;
    std::vector<double> coProductFloorScaled;
    std::vector<uint8_t> coProductUnboundedCapped;
    std::vector<double> coProductGamma;
    bool hasCoProductCredits = false;
    bool lockFixedTargetExcessZero = (hasCoProductTargets && fixedTargetCount > 0);
    bool coProductHarvestLocked = false;
    bool autoOnlyFailedUnbounded = false;
    auto sBoundsForSlot = [&](size_t c, bool enforceCoProdFloor) -> std::pair<double, double> {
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
    };
    LinearCost costRaw;
    LinearCost costMach;
    LinearCost costPower;
    LinearCost costMetric;
    LinearCost costByp;
    LinearCost costPars;
    LinearCost costOrphanRaw;
    LinearCost costPrimary;
    LinearCost costStage1;
    LinearCost costStage2;
    double balancedMachAlpha = 0.03;
    double balancedPowerAlpha = 0.0;
    double balancedPStar = 0.0;
    bool hasCachedBalancedCal = false;
    double cachedRefBalObj = 1.0;
    std::unordered_set<uint32_t> calActiveRecs;
    LpTerms stage1Terms;
    LpTerms stage2Terms;
    LpTerms termsPars;
    std::vector<double> candPrefPenalty;
    std::vector<double> candMaxPortAmt;
    std::vector<double> candMachFactor;
    bool isDiscretePrimary = false;
    bool isStrictByproductStage1 = false;
    bool customIncludesByproducts = false;
    bool useOrphanRawGuard = false;
    bool orphanGuardActive = false;
    double orphanMinObj = 0.0;
    std::vector<uint8_t> orphanZeroLocked;
    CapturedReducedCosts rcOrphan;
    double stage1Obj = 0.0;
    double stage1MaxCoeff = 1.0;
    bool stage1UsedRelaxedFeasTol = false;
    MPSolver::ResultStatus st1 = MPSolver::NOT_SOLVED;
    const double kInf = MPSolver::infinity();
    double accumPruneMs = absl::ToDoubleMilliseconds(absl::Now() - tPruneStart);
    double accumEvalMs = 0.0;
    double accumLpMs = 0.0;
    absl::Time tLpStart = absl::Now();

    for (size_t widenTier = 0; widenTier < maxWidenTiers; ++widenTier) {
        const absl::Time tTierPruneStart = absl::Now();
        size_t fwdUnreachedTargets = 0;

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
                    seedExtractableSupplied, exclPtr, tierCfg.depthSlack, /*recordTrace=*/true);
                if (fwd.cancelled) {
                    result.status = GeneratorStatus::Cancelled;
                    finalizeTiming();
                    return result;
                }
            }
            if (!tryExtractableFirst || fwd.unreachedTargets > 0) {
                fwd = runForwardReachabilityBfs(
                    seedAllSupplied, exclPtr, tierCfg.depthSlack, /*recordTrace=*/true);
            }
            if (fwd.cancelled) {
                result.status = GeneratorStatus::Cancelled;
                finalizeTiming();
                return result;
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
                    for (const std::string& mid : rec.compatible_machine_ids) {
                        auto mit = pkg->machine_index.find(mid);
                        if (mit == pkg->machine_index.end() || blacklistedMachines[mit->second]) {
                            continue;
                        }
                        if (!gamedata::isMachineVisibleForRecipe(
                                *pkg, index.m_visibility, globals, mid, rec.id)) {
                            continue;
                        }
                        key = static_cast<uint64_t>(mit->second) + 1ULL;
                        break;
                    }
                }
                recipeFamilyCache.emplace(rIdx, key);
                return key;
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
                    uint8_t nonExt = 0;
                    for (uint32_t inR : index.m_recipeStaticInputs[rIdx]) {
                        if (dists[inR] < kInfDist) sumD += dists[inR];
                        if (index.isNaturalRaw(inR) && !index.isExplicitRaw(inR) &&
                            index.packHasExtractors() && index.extractorsOf(inR).empty()) {
                            nonExt = 1;
                        }
                    }

                    const gamedata::Recipe& rec = pkg->recipes[rIdx];
                    double outAmtNorm = 0.0;
                    double totalOutNorm = 0.0;
                    for (const auto& p : rec.out) {
                        if (!p.res.has_value()) continue;
                        auto oit = index.m_resourceIdToIdx.find(*p.res);
                        if (oit == index.m_resourceIdToIdx.end()) continue;
                        const double amt = p.amount * p.chance;
                        if (amt <= kZeroEps || !std::isfinite(amt)) continue;
                        const double w = amt * resourceNormWeight(oit->second);
                        totalOutNorm += w;
                        if (oit->second == resIdx) {
                            outAmtNorm += amt * targetResNorm;
                        }
                    }

                    double totalInNorm = 0.0;
                    double bestInMass = -1.0;
                    uint32_t primaryIn = std::numeric_limits<uint32_t>::max();
                    for (const auto& p : rec.in) {
                        if (!p.res.has_value()) continue;
                        auto iit = index.m_resourceIdToIdx.find(*p.res);
                        if (iit == index.m_resourceIdToIdx.end()) continue;
                        const double amt = p.amount * p.chance;
                        if (amt <= kZeroEps || !std::isfinite(amt)) continue;
                        const double w = amt * resourceNormWeight(iit->second);
                        totalInNorm += w;
                        if (w > bestInMass) {
                            bestInMass = w;
                            primaryIn = iit->second;
                        }
                    }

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
                        getRecipeFamilyKey(rIdx),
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
                    return result;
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
                    seedUnlimitedSupplied, exclPtr, kInfDist, /*recordTrace=*/false);
                if (unlimFwd.cancelled) {
                    result.status = GeneratorStatus::Cancelled;
                    finalizeTiming();
                    return result;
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
    std::fill(aliveRec.begin(), aliveRec.end(), 0);
    for (uint32_t rIdx : backConeRecipes) {
        aliveRec[rIdx] = 1;
    }

    std::vector<uint32_t> aliveProducerCount(numRes, 0);
    std::unordered_map<uint32_t, std::vector<uint32_t>> coneConsumers;
    coneConsumers.reserve(backConeResources.size());

    auto recipeOutputsForCone = [&](uint32_t rIdx, std::vector<uint32_t>& outResList) {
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
    };

    std::vector<uint32_t> tmpOuts;
    for (uint32_t rIdx : backConeRecipes) {
        recipeOutputsForCone(rIdx, tmpOuts);
        for (uint32_t outRes : tmpOuts) {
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

    std::fill(producible.begin(), producible.end(), 0);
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
                recipeOutputsForCone(rIdx, tmpOuts);
                for (uint32_t outRes : tmpOuts) {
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
            if (allMachinesBlockedByExtraInputsPred(rIdx, bootResPred, nullptr, /*ignoreRateInvariant=*/true)) {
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
                if (allMachinesBlockedByExtraInputsPred(r1, bootResPred, nullptr, /*ignoreRateInvariant=*/true)) {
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
                        if (isPassiveZeroEnergyRegenerator(r2)) continue;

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
                        if (allMachinesBlockedByExtraInputsPred(r2, bootWithMid, nullptr, /*ignoreRateInvariant=*/true)) {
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
                            if (isPassiveZeroEnergyRegenerator(r2)) continue;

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
                            if (allMachinesBlockedByExtraInputsPred(r2, bootWithMid1, nullptr, /*ignoreRateInvariant=*/true)) {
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
                                    if (isPassiveZeroEnergyRegenerator(r3)) continue;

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
                                    if (allMachinesBlockedByExtraInputsPred(r3, bootWithMid2, nullptr, /*ignoreRateInvariant=*/true)) {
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
                recipeOutputsForCone(rIdx, tmpOuts);
                for (uint32_t outRes : tmpOuts) {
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

    // Helper: Build Tier 1 Structural Reachability Diagnostics
    auto buildTier1StructuralDiagnostics = [&](const std::vector<uint32_t>& unreachableTargets,
                                               const std::unordered_map<uint32_t, std::string>* evalBlockMsgs) {
        result.status = GeneratorStatus::Infeasible;
        result.infeasibility.tier = 1;
        result.infeasibility.max_achievable_saturation = 0.0;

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
                    } else if (reason == RecipeRejectReason::BlacklistedMachines) {
                        for (const std::string& mid : pkg->recipes[rIdx].compatible_machine_ids) {
                            auto mit = pkg->machine_index.find(mid);
                            if (mit != pkg->machine_index.end() && blacklistedMachines[mit->second]) {
                                blacklistedMachHits.push_back(mid);
                            }
                        }
                    } else if (reason == RecipeRejectReason::PickerFilter) {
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
                    } else if (reason == RecipeRejectReason::VisibilityHidden ||
                               reason == RecipeRejectReason::NoVisibleMachine) {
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
            result.infeasibility.diagnostics.push_back(std::move(diag));
        }
    };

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
                continue;
            }
            result.stats.prune_time_ms = accumPruneMs;
            buildTier1StructuralDiagnostics(unreachableTargets, nullptr);
            finalizeTiming();
            return result;
        }
    }

    // Pass 3: Bounded Byproduct Recycling & Disposal Closure
    std::fill(inConeRes.begin(), inConeRes.end(), 0);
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
        recipeOutputsForCone(rIdx, tmpOuts);
        const bool isMultiOutput = (tmpOuts.size() > 1);
        for (uint32_t outRes : tmpOuts) {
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
                return result;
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
            recipeOutputsForCone(rIdx, tmpOuts);
            const bool recMultiOut = (tmpOuts.size() > 1);
            for (uint32_t outRes : tmpOuts) {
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

    // ------------------------------------------------------------------------
    // 2. Stage C — Candidate (recipe, machine, params) Pre-Solve Evaluation
    // ------------------------------------------------------------------------
    const absl::Time tEvalStart = absl::Now();

    candidates.clear();
    candidates.reserve(finalConeRecipes.size() * 2);
    std::unordered_map<uint32_t, std::string> evalBlockMsgs;
    std::vector<uint32_t> evalBlockedRecipesThisTier;
    size_t evalCounter = 0;

    // Precompute profiles whose parameters overlap req.default_param_overrides so unrelated
    // machines stay on the collectUi=false fast path during Stage C evaluation.
    std::unordered_set<std::string> profsWithDefaultOverride;
    if (!req.default_param_overrides.empty()) {
        for (const auto& p : pkg->profiles) {
            for (const std::string& pid : p.params) {
                if (req.default_param_overrides.find(pid) != req.default_param_overrides.end()) {
                    profsWithDefaultOverride.insert(p.id);
                    break;
                }
            }
        }
    }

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
        // Preserve explicitly set params too
        for (const auto& [k, v] : params) {
            if (cand.params.find(k) == cand.params.end()) {
                cand.params[k] = v;
            }
        }
        cand.craft_time_s = eval.craft_time_s;
        cand.is_preferred_machine = isPreferred;
        cand.is_alternate = isAlt;
        cand.complexity_weight = pkg->effectiveMachineComplexityWeight(pkg->machines[mIdx]);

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
            if (mc.form == gamedata::MetricFormKind::PerMachine && std::isfinite(mc.coeff)) {
                cand.metric_per_craft[mc.metric_id] = mc.coeff * cand.craft_time_s;
            } else if (mc.form == gamedata::MetricFormKind::PerCraft && std::isfinite(mc.coeff)) {
                cand.metric_per_craft[mc.metric_id] = mc.coeff;
            }
        }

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
                if (candidateDominates(list[j], list[i], objectiveMetrics, index.m_linearMetrics)) {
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

    auto expandAutoEnumForSeed = [&](uint32_t rIdx,
                                     uint32_t mIdx,
                                     const std::string& machId,
                                     const gamedata::Profile* prof,
                                     const std::unordered_map<std::string, gamedata::ParamValue>& seedParams,
                                     const gamedata::NodeEval& seedEval,
                                     bool isPreferred,
                                     bool isAlt,
                                     std::vector<EvaluatedCandidate>& outList) {
        const size_t beforeCount = outList.size();
        extractCandidate(rIdx, mIdx, machId, seedParams, seedEval, isPreferred, isAlt, outList);
        if (prof == nullptr) return;
        auto aepIt = profAutoEnumParams.find(prof->id);
        if (aepIt == profAutoEnumParams.end() || aepIt->second.empty()) return;

        const gamedata::Recipe& rec = pkg->recipes[rIdx];
        // Mega-port recipes (e.g. > 32 static I/O ports like planetary/galaxy extractors) can
        // multiply into tens of thousands of dense LP entries under multi-enum Cartesian expansion;
        // when the seed (respecting default_param_overrides) already succeeded, keep it directly.
        if (outList.size() > beforeCount &&
            (index.m_recipeStaticInputs[rIdx].size() + index.m_recipeStaticOutputs[rIdx].size()) > 32) {
            return;
        }
        const bool recipeHasCondPorts =
            profHasCondPorts[prof->id] ||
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
            machCands.push_back(outList.back());
            outList.pop_back();
        }

        for (const auto& aep : aepIt->second) {
            std::vector<SeedState> nextFrontier;
            for (const auto& state : frontier) {
                auto visIt = state.param_visible.find(aep.param_id);
                if (visIt != state.param_visible.end() && !visIt->second) {
                    nextFrontier.push_back(state);
                    continue;
                }
                std::string baseKey;
                if (auto rkIt = state.resolved_params.find(aep.param_id);
                    rkIt != state.resolved_params.end() && rkIt->second.isString()) {
                    baseKey = rkIt->second.asString();
                }

                // Collect tier-capped candidate option keys (always preserving baseKey via baseline)
                std::vector<std::string> probeKeys;
                probeKeys.reserve(std::min(aep.oset->options.size(), kMaxAutoEnumOptionsPerParam));

                size_t startIdx = 0;
                if (!aep.pdef->has_default && !baseKey.empty()) {
                    if (auto bIdxIt = aep.oset->option_index_by_key.find(baseKey);
                        bIdxIt != aep.oset->option_index_by_key.end()) {
                        startIdx = bIdxIt->second + 1;
                    }
                }
                for (size_t oi = startIdx; oi < aep.oset->options.size(); ++oi) {
                    if (probeKeys.size() >= kMaxAutoEnumOptionsPerParam) break;
                    const auto& opt = aep.oset->options[oi];
                    if (opt.key == baseKey) continue;
                    if (aep.tier_cap.has_value()) {
                        const auto val = optionNumericAttr(*aep.oset, opt, aep.tier_cap->attr_name);
                        if (val.has_value() && *val > aep.tier_cap->cap_value + 1e-9) {
                            continue;
                        }
                    }
                    probeKeys.push_back(opt.key);
                }

                nextFrontier.push_back(state);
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

                for (const std::string& optKey : probeKeys) {
                    if (machCands.size() >= kMaxAutoEnumVariantsPerMachine &&
                        nextFrontier.size() >= kMaxAutoEnumVariantsPerMachine) {
                        break;
                    }
                    if ((++evalCounter & 63u) == 0 && isCancelled(cancelFlag)) {
                        return;
                    }
                    auto trialParams = state.explicit_params;
                    trialParams[aep.param_id] = gamedata::ParamValue::string(optKey);

                    const gamedata::NodeEval trialEval = gamedata::evaluateNode(
                        *pkg, machId, rec.id, trialParams, globals, {}, /*collectUi=*/false, /*linearMetricsOnly=*/true);
                    if (trialEval.status == gamedata::EvalStatus::BLOCKED ||
                        trialEval.status == gamedata::EvalStatus::ERROR) {
                        continue;
                    }
                    auto rkIt = trialEval.resolved_params.find(aep.param_id);
                    if (rkIt == trialEval.resolved_params.end() ||
                        !rkIt->second.isString() ||
                        rkIt->second.asString() != optKey) {
                        // Option failed allowed_if and fell back; skip without emitting duplicate
                        continue;
                    }

                    const size_t prevSz = machCands.size();
                    extractCandidate(rIdx, mIdx, machId, trialParams, trialEval, isPreferred, isAlt, machCands);
                    if (machCands.size() > prevSz) {
                        if (nextFrontier.size() < kMaxAutoEnumVariantsPerMachine) {
                            nextFrontier.push_back(SeedState{
                                std::move(trialParams),
                                trialEval.resolved_params,
                                trialEval.param_visible
                            });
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
            if (nextFrontier.size() > kMaxAutoEnumVariantsPerMachine) {
                nextFrontier.resize(kMaxAutoEnumVariantsPerMachine);
            }
            frontier = std::move(nextFrontier);
        }

        for (auto& c : machCands) {
            c.variant_order = static_cast<uint32_t>(outList.size());
            outList.push_back(std::move(c));
        }
    };

    size_t enumExpandedCandidates = 0;
    auto evaluateRecipesBatch = [&](const std::vector<uint32_t>& batch) -> bool {
        for (uint32_t rIdx : batch) {
        const gamedata::Recipe& rec = pkg->recipes[rIdx];
        const bool isAlt = isAlternateRecipe(rec);

        // Select compatible visible non-blacklisted machines
        std::vector<std::string> candidateMachines;
        candidateMachines.reserve(rec.compatible_machine_ids.size());
        for (const std::string& mid : rec.compatible_machine_ids) {
            if (!gamedata::isMachineVisibleForRecipe(*pkg, index.m_visibility, globals, mid, rec.id)) {
                continue;
            }
            auto mit = pkg->machine_index.find(mid);
            if (mit == pkg->machine_index.end() || blacklistedMachines[mit->second]) {
                continue;
            }
            candidateMachines.push_back(mid);
        }
        if (candidateMachines.empty()) {
            continue;
        }

        // Apply preferred_machines_only when at least one preferred machine matches
        if (req.preferred_machines_only && !preferredMachineRank.empty()) {
            std::string bestPref;
            size_t bestRank = std::numeric_limits<size_t>::max();
            for (const std::string& mid : candidateMachines) {
                auto pit = preferredMachineRank.find(mid);
                if (pit != preferredMachineRank.end() && pit->second < bestRank) {
                    bestRank = pit->second;
                    bestPref = mid;
                }
            }
            if (!bestPref.empty()) {
                candidateMachines.assign(1, bestPref);
            }
        }

        // Check if this recipe's candidates are invariant across widening tiers and already cached
        bool canCacheRecipeEval = largeConeMode && !index.m_recipeHasResourceParam[rIdx];
        if (canCacheRecipeEval) {
            for (const std::string& mid : candidateMachines) {
                auto mit = pkg->machine_index.find(mid);
                if (mit != pkg->machine_index.end() && machineHasExtraResourceParam[mit->second]) {
                    canCacheRecipeEval = false;
                    break;
                }
            }
        }
        if (canCacheRecipeEval) {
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

        for (const std::string& machId : candidateMachines) {
            if ((++evalCounter & 63u) == 0 && isCancelled(cancelFlag)) {
                result.status = GeneratorStatus::Cancelled;
                return false;
            }

            const auto mit = pkg->machine_index.find(machId);
            if (mit == pkg->machine_index.end()) continue;
            const uint32_t mIdx = static_cast<uint32_t>(mit->second);
            const gamedata::Machine& mach = pkg->machines[mIdx];
            const gamedata::Profile* prof = pkg->findProfile(mach.profile);
            const bool isPreferred = (preferredMachineRank.count(machId) > 0);
            const bool hasAutoEnum =
                (prof != nullptr && profAutoEnumParams.find(prof->id) != profAutoEnumParams.end());

            const bool needsUi =
                (prof != nullptr && profsWithDefaultOverride.count(prof->id) > 0) ||
                index.m_recipeHasResourceParam[rIdx] != 0 ||
                machineHasExtraResourceParam[mIdx] != 0;

            if (!needsUi) {
                static const std::unordered_map<std::string, gamedata::ParamValue> kEmptyParams;
                gamedata::NodeEval fastEval = gamedata::evaluateNode(
                    *pkg, machId, rec.id, kEmptyParams, globals, {}, /*collectUi=*/false, /*linearMetricsOnly=*/true);
                const size_t beforeMach = recipeCands.size();
                if (hasAutoEnum) {
                    expandAutoEnumForSeed(rIdx, mIdx, machId, prof, kEmptyParams, fastEval,
                                          isPreferred, isAlt, recipeCands);
                } else {
                    extractCandidate(rIdx, mIdx, machId, kEmptyParams, fastEval, isPreferred, isAlt, recipeCands);
                }
                if (recipeCands.size() > beforeMach) ++baseMachineCandSlots;
                continue;
            }

            auto params = gamedata::resolveInitialNodeParams(*pkg, machId, rec.id, &globals);
            std::unordered_map<std::string, gamedata::ParamValue> explicitOverrides;
            gamedata::NodeEval baseEval = gamedata::evaluateNode(
                *pkg, machId, rec.id, params, globals, {}, /*collectUi=*/true, /*linearMetricsOnly=*/true);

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
                        *pkg, machId, rec.id, params, globals, {}, /*collectUi=*/true, /*linearMetricsOnly=*/true);
                }
            }

            // Detect dynamic resource_choice parameters used by recipe ports or active extra_ports
            // that were not overridden by the user and have > 1 allowed resource
            std::vector<std::pair<std::string, bool>> choiceParams; // (param_id, is_output_only)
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

            if (choiceParams.empty()) {
                const size_t beforeMach = recipeCands.size();
                if (hasAutoEnum) {
                    expandAutoEnumForSeed(rIdx, mIdx, machId, prof, explicitOverrides, baseEval,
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
                    filtered.reserve(std::min(allowed.size(), kMaxResourceChoiceVariants));

                    // Keep current resolved choice first if usable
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
                        if (filtered.size() >= kMaxResourceChoiceVariants) break;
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
                            if (nextVariants.size() >= kMaxResourceChoiceVariants) break;
                            auto copy = paramVariants[bi];
                            copy[pid] = gamedata::ParamValue::string(rid);
                            nextVariants.push_back(std::move(copy));
                            auto expCopy = explicitVariants[bi];
                            expCopy[pid] = gamedata::ParamValue::string(rid);
                            nextExplicit.push_back(std::move(expCopy));
                        }
                        if (nextVariants.size() >= kMaxResourceChoiceVariants) break;
                    }
                    if (!nextVariants.empty()) {
                        paramVariants = std::move(nextVariants);
                        explicitVariants = std::move(nextExplicit);
                    }
                }

                for (size_t vi = 0; vi < paramVariants.size(); ++vi) {
                    const gamedata::NodeEval variantEval = (vi == 0 && paramVariants[vi] == params)
                        ? baseEval
                        : gamedata::evaluateNode(
                              *pkg, machId, rec.id, paramVariants[vi], globals, {},
                              /*collectUi=*/false, /*linearMetricsOnly=*/true);
                    const size_t beforeMach = recipeCands.size();
                    if (hasAutoEnum) {
                        expandAutoEnumForSeed(rIdx, mIdx, machId, prof, explicitVariants[vi], variantEval,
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
            enumExpandedCandidates += (recipeCands.size() - baseMachineCandSlots);
        }
        if (recipeCands.empty()) {
            evalBlockedRecipesThisTier.push_back(rIdx);
        }
        if (canCacheRecipeEval) {
            stableEvalCache.emplace(rIdx, recipeCands);
        }
        for (auto& c : recipeCands) {
            candidates.push_back(std::move(c));
        }
        }
        return true;
    };

    if (!evaluateRecipesBatch(finalConeRecipes)) {
        finalizeTiming();
        return result;
    }

    result.stats.evaluated_candidates = candidates.size();
    result.stats.enum_expanded_candidates = enumExpandedCandidates;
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
                continue;
            }
            buildTier1StructuralDiagnostics(unreachableAfterEval, &evalBlockMsgs);
            finalizeTiming();
            return result;
        }
    }

    if (isCancelled(cancelFlag)) {
        result.status = GeneratorStatus::Cancelled;
        finalizeTiming();
        return result;
    }

    // ------------------------------------------------------------------------
    // 3. Stage D — 3-Stage Lexicographic GLOP LP Formulation
    // ------------------------------------------------------------------------
    tLpStart = absl::Now();

    strictPerpetualBanRecs.clear();

    auto buildAndSolveStageD1 = [&](bool reuseBalancedCal = false) {
    // Build compact cone resource table
    coneResources.clear();
    std::fill(resToConeSlot.begin(), resToConeSlot.end(), -1);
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
            costPars.u[c] += std::clamp(1e-5 * wNorm, 1e-6, 1e-3) * resScale[c];
        }
        if (sVars[c] != nullptr && sVars[c]->ub() > 0.0 && !isCoProductTargetRes[resIdx]) {
            costByp.s[c] += wNorm * resScale[c];
            costPars.s[c] += std::clamp(1e-4 * wNorm, 1e-5, 1e-2) * resScale[c];
        }
    }

    const std::string& metricId = req.objective_metric_id;
    double maxXPars = 1e-12;
    candPrefPenalty.assign(numCands, 0.0);
    candMaxPortAmt.assign(numCands, 1.0);
    candMachFactor.assign(numCands, 1.0);
    for (size_t k = 0; k < numCands; ++k) {
        const auto& cand = candidates[k];
        const double prefFactor = cand.is_preferred_machine ? 0.5 : 1.0;
        const double altPenalty = cand.is_alternate ? 0.01 : 0.0;
        candPrefPenalty[k] = 0.05 * prefFactor + altPenalty;
        maxXPars = std::max(maxXPars, (cand.craft_time_s + candPrefPenalty[k]) * candScale[k]);
        double maxAmt = 1.0;
        for (const auto& [_, amt] : cand.in_amounts) maxAmt = std::max(maxAmt, amt);
        for (const auto& [_, amt] : cand.out_amounts) maxAmt = std::max(maxAmt, amt);
        candMaxPortAmt[k] = maxAmt;
        candMachFactor[k] = cand.craft_time_s * candScale[k];
    }
    const double invMaxXPars = 1.0 / maxXPars;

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

        if (!metricId.empty()) {
            auto mit = cand.metric_per_craft.find(metricId);
            if (mit != cand.metric_per_craft.end() && mit->second > 0.0) {
                costMetric.x[k] += mit->second * candScale[k];
            }
        }
        if (balancedPowerMetricId.has_value()) {
            auto pit = cand.metric_per_craft.find(*balancedPowerMetricId);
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

        costPars.x[k] += ((cand.craft_time_s + candPrefPenalty[k]) * candScale[k]) * invMaxXPars;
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
    st1 = MPSolver::NOT_SOLVED;

    if (useOrphanRawGuard) {
        const LpTerms orphanTerms = bindLinearCost(costOrphanRaw, xVars, uVars, sVars);
        if (!orphanTerms.empty()) {
            double orphanMaxCoeff = 1.0;
            const MPSolver::ResultStatus st0 =
                solveMinimizeStage(*solver, orphanTerms, orphanMinObj, &orphanMaxCoeff);
            if (st0 == MPSolver::INFEASIBLE) {
                st1 = MPSolver::INFEASIBLE;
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
    if (fixedTargetCount == 0 && coProductTargetCount > 0 && st1 != MPSolver::INFEASIBLE) {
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
                *solver, /*allowFeasTolRelaxOnInfeasible=*/false, /*allNonNegativeBounded=*/false);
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
            st1 = MPSolver::NOT_SOLVED;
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
            *solver, /*allowFeasTolRelaxOnInfeasible=*/false, /*allNonNegativeBounded=*/false);
        if (maxSt == MPSolver::INFEASIBLE) {
            st1 = MPSolver::INFEASIBLE;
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
            st1 = maxSt;
            return;
        }
    }

    //      overclocking and huge slow zero-raw exploits while preserving genuine recycling loops.
    if (req.objective == GeneratorObjectiveKind::Balanced && st1 != MPSolver::INFEASIBLE) {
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
        auto evalCurrentSolution = [&](double& outRaw, double& outMach, double& outPwr, double* outRawAnchor = nullptr) {
            std::vector<double> xCal(numCands, 0.0);
            std::vector<double> uCal(numConeRes, 0.0);
            std::vector<double> sCal(numConeRes, 0.0);
            for (size_t k = 0; k < numCands; ++k) {
                xCal[k] = readCalVal(xVars[k]);
                if (xCal[k] > kScaledZeroEps) {
                    calActiveRecs.insert(candidates[k].recipe_idx);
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
            for (size_t k = 0; k < numCands; ++k) {
                if (xVars[k] != nullptr && xVars[k]->ub() > 0.0 && std::isfinite(lc.x[k]) && lc.x[k] != 0.0) {
                    maxAbs = std::max(maxAbs, std::abs(lc.x[k]));
                }
            }
            for (size_t c = 0; c < numConeRes; ++c) {
                if (uVars[c] != nullptr && uVars[c]->ub() > 0.0 && std::isfinite(lc.u[c]) && lc.u[c] != 0.0) {
                    maxAbs = std::max(maxAbs, std::abs(lc.u[c]));
                }
                if (sVars[c] != nullptr && sVars[c]->ub() > 0.0 && std::isfinite(lc.s[c]) && lc.s[c] != 0.0) {
                    maxAbs = std::max(maxAbs, std::abs(lc.s[c]));
                }
            }
            const double scale = std::max(1e-30, maxAbs);
            const double scaledUb = std::isfinite(ub) ? (ub / scale) : kInf;
            MPConstraint* row = solver->MakeRowConstraint(-kInf, scaledUb);
            constexpr double kMinScaledCoeff = 1e-12;
            for (size_t k = 0; k < numCands; ++k) {
                if (xVars[k] != nullptr && xVars[k]->ub() > 0.0 && std::isfinite(lc.x[k]) && lc.x[k] != 0.0) {
                    const double sc = lc.x[k] / scale;
                    if (std::abs(sc) > kMinScaledCoeff) row->SetCoefficient(xVars[k], sc);
                }
            }
            for (size_t c = 0; c < numConeRes; ++c) {
                if (uVars[c] != nullptr && uVars[c]->ub() > 0.0 && std::isfinite(lc.u[c]) && lc.u[c] != 0.0) {
                    const double sc = lc.u[c] / scale;
                    if (std::abs(sc) > kMinScaledCoeff) row->SetCoefficient(uVars[c], sc);
                }
                if (sVars[c] != nullptr && sVars[c]->ub() > 0.0 && std::isfinite(lc.s[c]) && lc.s[c] != 0.0) {
                    const double sc = lc.s[c] / scale;
                    if (std::abs(sc) > kMinScaledCoeff) row->SetCoefficient(sVars[c], sc);
                }
            }
            return row;
        };

        const double rawMaxC = costRaw.maxAbsCoeff();

        // Probe 1a: Pure min-machine baseline -> exact mStar (immune to outlier recipe craft times)
        const LpTerms pureMachTerms = bindLinearCost(costMach, xVars, uVars, sVars);
        double calMachObj = 0.0;
        const MPSolver::ResultStatus stCalMach = solveMinimizeStage(*solver, pureMachTerms, calMachObj);
        if (stCalMach == MPSolver::INFEASIBLE) {
            st1 = MPSolver::INFEASIBLE;
        } else {
            double mStar = 0.0;
            double rAtMStar = 0.0;
            double rAnchorAtMStar = 0.0;
            double pAtMStar = 0.0;
            if (stCalMach == MPSolver::OPTIMAL) {
                evalCurrentSolution(rAtMStar, mStar, pAtMStar, &rAnchorAtMStar);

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
                            /*maxTotalMs=*/1500,
                            /*forceFreshBasis=*/true) == MPSolver::OPTIMAL) {
                        double mCheck = 0.0;
                        evalCurrentSolution(rAtMStar, mCheck, pAtMStar, &rAnchorAtMStar);
                    }
                    lockMachRow->Clear();
                    lockMachRow->SetBounds(-kInf, kInf);
                }
            }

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
                    *solver, purePwrTerms, calPwrObj, nullptr, /*allowFeasTolRelaxOnInfeasible=*/true);
                if (stCalPwr == MPSolver::OPTIMAL) {
                    double mTmp = 0.0;
                    evalCurrentSolution(rAtPStar, mTmp, pStar, &rAnchorAtPStar);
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
                outRelaxed);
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
            outRelaxed);
    };

    if (st1 != MPSolver::INFEASIBLE) {
        const bool useRegimeACredits =
            (fixedTargetCount > 0 && coProductTargetCount > 0 &&
             !isStrictByproductStage1 && !coProductHarvestLocked);
        if (useRegimeACredits) {
            st1 = solveWithCoProductCredits(
                costStage1, stage1Terms, stage1Obj, &stage1MaxCoeff, &stage1UsedRelaxedFeasTol);
        } else {
            st1 = solveMinimizeStage(
                *solver, stage1Terms, stage1Obj, &stage1MaxCoeff,
                /*allowFeasTolRelaxOnInfeasible=*/false,
                /*maxTotalMs=*/0,
                /*forceFreshBasis=*/false,
                &stage1UsedRelaxedFeasTol);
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
                    &stage1UsedRelaxedFeasTol);
            }
        }
    }
    }; // end buildAndSolveStageD1

    // In Strict mode, verify that every active recipe is externally grounded (reachable from
    // either an active external supply u_c > 0 or a genuine zero-input generator/extractor).
    // Any active strongly-connected component with zero incoming external mass is a provable
    // matter-amplifying perpetual-motion cycle (e.g. multi-step pack stoichiometry bugs); ban
    // the single highest-expansion recipe in the source ungrounded SCC and re-solve cleanly.
    auto eliminateStrictUngroundedCycles = [&]() {
        if (req.auto_raw_inputs || req.inputs.empty() || st1 != MPSolver::OPTIMAL) {
            return;
        }
        constexpr int kMaxUngroundedRounds = 16;
        bool recalibratedOnce = false;
        bool anyBannedThisCall = false;
        bool bannedCalRecipe = false;
        for (int round = 0; round < kMaxUngroundedRounds; ++round) {
            if (st1 != MPSolver::OPTIMAL) break;
            const size_t curCandN = candidates.size();
            const size_t curConeN = coneResources.size();

            std::vector<size_t> activeKs;
            std::vector<int> activePos(curCandN, -1);
            for (size_t k = 0; k < curCandN; ++k) {
                if (xVars[k] != nullptr && xVars[k]->solution_value() > kScaledZeroEps) {
                    activePos[k] = static_cast<int>(activeKs.size());
                    activeKs.push_back(k);
                }
            }
            if (activeKs.empty()) break;

            // Compute total physical supply per cone slot so 1e-9 GLOP primal dust on uVars[c]
            // cannot falsely ground an unused listed external input.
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

            // Build active directed producer -> consumer adjacency over non-energy resources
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

            // Collect ungrounded active nodes
            std::vector<size_t> ungroundedNodes;
            for (size_t ai = 0; ai < nAct; ++ai) {
                if (!grounded[ai]) ungroundedNodes.push_back(ai);
            }

            uint32_t banRecIdx = kInfDist;
            double bestRatio = -1.0;
            double bestFlow = -1.0;
            const char* detectKind = "ungrounded";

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

            std::vector<uint32_t> batchBanRecs;
            if (!ungroundedNodes.empty()) {
                // Tarjan SCC on ungrounded subgraph to locate a source ungrounded SCC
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
                    uint32_t sccBestRec = kInfDist;
                    double sccBestRatio = -1.0;
                    double sccBestFlow = -1.0;
                    for (size_t ai : sccs[si]) {
                        const size_t k = activeKs[ai];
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
            } else {
                // Exact Farkas perpetual-motion check on active non-extractor candidates:
                // Even when a grounded byproduct trickle touches an active cycle, a subset of
                // non-extractor recipes is a provable self-sustaining matter-creating cycle iff
                // there exists z >= 0, sum(z) = 1 such that A_nonEnergy * z >= 0 and
                // sum_r (A_nonEnergy * z)_r > 0 (net positive non-energy matter created with
                // zero external feedstock consumption).
                std::vector<size_t> nonExtKs;
                nonExtKs.reserve(nAct);
                for (size_t k : activeKs) {
                    const auto& cand = candidates[k];
                    if (cand.is_extractor || index.isExtractorRecipe(cand.recipe_idx) ||
                        index.isStrictWorldExtractor(cand.recipe_idx)) {
                        continue;
                    }
                    nonExtKs.push_back(k);
                }

                // Precompute non-energy input/output sets (excluding optional machine fuel
                // extra_ports) and iteratively peel dead-end converters / unproduced chains
                // so volume-expanding dead-ends (e.g. Water -> Steam boilers) never mask or
                // get blamed for a true self-sustaining cycle.
                auto peelCycleCore = [&](std::vector<size_t>& ks, bool peelUnproducedInputs) {
                    if (ks.empty()) return;
                    const size_t m = ks.size();
                    std::vector<std::vector<uint32_t>> kIns(m);
                    std::vector<std::vector<uint32_t>> kOuts(m);
                    for (size_t i = 0; i < m; ++i) {
                        const auto& cand = candidates[ks[i]];
                        const bool dropOptionalMachineExtraIn =
                            recipeHasAnyExtraIn(cand.recipe_idx) &&
                            summarizeRecipeExtraInputs(cand.recipe_idx, nullptr).in_count == 0;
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
                                // Keep pure matter-duplicating 0-input recipes if ever non-extractor,
                                // drop dead-end converters whose outputs feed nothing in the core.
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

                peelCycleCore(nonExtKs, /*peelUnproducedInputs=*/true);

                if (!nonExtKs.empty()) {
                    // Pass 1: flow-weighted columns so high-flow perpetual cycles (e.g. TNM)
                    // dominate trace volume-expanding boiler loops.
                    // Pass 2 (fallback): per-candidate output-mass normalization so small
                    // perpetual sub-cycles under 1e6/s flows (e.g. EOH) are still caught.
                    const size_t nF = nonExtKs.size();
                    std::vector<double> candOutNorms(nF, 0.0);
                    double maxOutFlowNorm = 0.0;
                    for (size_t i = 0; i < nF; ++i) {
                        const size_t k = nonExtKs[i];
                        double outNorm = 0.0;
                        for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
                            if (!index.isRateInvariant(resIdx) && amt > kZeroEps) {
                                outNorm += amt * resourceNormWeight(resIdx);
                            }
                        }
                        candOutNorms[i] = outNorm;
                        const double flow = std::max(0.0, xVars[k]->solution_value()) * candScale[k];
                        maxOutFlowNorm = std::max(maxOutFlowNorm, flow * outNorm);
                    }

                    auto runFarkasPass = [&](bool flowWeighted) -> bool {
                        std::unique_ptr<MPSolver> farkas = createGlopSolver("StrictPerpetualCheck");
                        if (farkas == nullptr) return false;

                        std::vector<MPVariable*> zVars(nF, nullptr);
                        std::vector<double> colScale(nF, 1.0);
                        std::unordered_map<uint32_t, std::vector<std::pair<size_t, double>>> resCols;

                        MPConstraint* normRow = farkas->MakeRowConstraint(1.0, 1.0);
                        operations_research::MPObjective* obj = farkas->MutableObjective();
                        obj->SetMaximization();

                        const double invMaxFlow = (maxOutFlowNorm > 1e-30) ? (1.0 / maxOutFlowNorm) : 0.0;
                        for (size_t i = 0; i < nF; ++i) {
                            const size_t k = nonExtKs[i];
                            if (flowWeighted) {
                                const double flow = std::max(0.0, xVars[k]->solution_value()) * candScale[k];
                                colScale[i] = (invMaxFlow > 0.0) ? (flow * invMaxFlow) : 1.0;
                            } else {
                                colScale[i] = (candOutNorms[i] > 1e-30) ? (1.0 / candOutNorms[i]) : 1.0;
                            }
                            zVars[i] = farkas->MakeNumVar(0.0, 1.0, "z_" + std::to_string(i));
                            normRow->SetCoefficient(zVars[i], 1.0);

                            std::unordered_map<uint32_t, double> netByRes;
                            const bool dropOptionalMachineExtraIn =
                                recipeHasAnyExtraIn(candidates[k].recipe_idx) &&
                                summarizeRecipeExtraInputs(candidates[k].recipe_idx, nullptr).in_count == 0;
                            const auto& statIn = index.m_recipeStaticInputs[candidates[k].recipe_idx];
                            for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
                                if (!index.isRateInvariant(resIdx) && amt > kZeroEps) {
                                    netByRes[resIdx] += amt;
                                }
                            }
                            for (const auto& [resIdx, amt] : candidates[k].in_amounts) {
                                if (!index.isRateInvariant(resIdx) && amt > kZeroEps) {
                                    // Skip machine-specific fuel extra_ports (e.g. fluid-steam on steam
                                    // machines when an electric machine runs the same recipe without it)
                                    // so fuel ports cannot mask a static perpetual-motion cycle.
                                    if (dropOptionalMachineExtraIn &&
                                        !std::binary_search(statIn.begin(), statIn.end(), resIdx)) {
                                        continue;
                                    }
                                    netByRes[resIdx] -= amt;
                                }
                            }
                            double colNetSum = 0.0;
                            for (const auto& [resIdx, netAmt] : netByRes) {
                                if (std::abs(netAmt) <= kZeroEps) continue;
                                const double coeff = netAmt * resourceNormWeight(resIdx) * colScale[i];
                                resCols[resIdx].emplace_back(i, coeff);
                                colNetSum += coeff;
                            }
                            obj->SetCoefficient(zVars[i], colNetSum);
                        }

                        for (const auto& [resIdx, terms] : resCols) {
                            MPConstraint* rRow = farkas->MakeRowConstraint(0.0, kInf);
                            for (const auto& [i, coeff] : terms) {
                                rRow->SetCoefficient(zVars[i], coeff);
                            }
                        }

                        const MPSolver::ResultStatus fSt = farkas->Solve();
                        if (fSt == MPSolver::OPTIMAL && obj->Value() > 1e-6) {
                            detectKind = "self-sustaining";
                            std::vector<size_t> suppKs;
                            for (size_t i = 0; i < nF; ++i) {
                                if (zVars[i]->solution_value() > 1e-6) {
                                    suppKs.push_back(nonExtKs[i]);
                                }
                            }
                            std::vector<size_t> peeledSupp = suppKs;
                            peelCycleCore(peeledSupp, /*peelUnproducedInputs=*/false);
                            const auto& finalSupp = peeledSupp.empty() ? suppKs : peeledSupp;
                            for (size_t k : finalSupp) {
                                considerBanCandidate(k);
                            }
                            return true;
                        }
                        return false;
                    };

                    if (!(maxOutFlowNorm > 1e-30 && runFarkasPass(/*flowWeighted=*/true))) {
                        runFarkasPass(/*flowWeighted=*/false);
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

            // Try batch-banning disjoint source SCCs first; fall back to single highest-ratio
            // recipe if the batch makes Stage 1 non-optimal.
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
                    *solver, stage1Terms, stage1Obj, &stage1MaxCoeff,
                    /*allowFeasTolRelaxOnInfeasible=*/false, /*maxTotalMs=*/0, /*forceFreshBasis=*/false,
                    &stage1UsedRelaxedFeasTol);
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

            std::vector<uint32_t> activeBanList;
            std::vector<size_t> bannedCands;
            if (batchBanRecs.size() > 1) {
                VLOG(1) << "ProductionGenerator: Strict-mode " << detectKind << " cycles detected ("
                        << activeKs.size() << " active nodes); batch-banning " << batchBanRecs.size()
                        << " disjoint source SCC recipes and re-solving.";
                activeBanList = batchBanRecs;
                st1 = banAndSolve(activeBanList, bannedCands);
                if (st1 != MPSolver::OPTIMAL) {
                    rollbackBan(activeBanList, bannedCands);
                    activeBanList.assign(1, banRecIdx);
                    st1 = banAndSolve(activeBanList, bannedCands);
                }
            } else {
                VLOG(1) << "ProductionGenerator: Strict-mode " << detectKind << " cycle detected ("
                        << activeKs.size() << " active nodes); banning recipe '"
                        << pkg->recipes[banRecIdx].id << "' (ratio=" << bestRatio << ") and re-solving.";
                activeBanList.assign(1, banRecIdx);
                st1 = banAndSolve(activeBanList, bannedCands);
            }
            if (st1 != MPSolver::OPTIMAL) {
                // Rollback if no externally grounded alternative exists
                rollbackBan(activeBanList, bannedCands);
                st1 = solveMinimizeStage(
                    *solver, stage1Terms, stage1Obj, &stage1MaxCoeff,
                    /*allowFeasTolRelaxOnInfeasible=*/false, /*maxTotalMs=*/0, /*forceFreshBasis=*/false,
                    &stage1UsedRelaxedFeasTol);
                break;
            }
            anyBannedThisCall = true;
            for (uint32_t rIdx : activeBanList) {
                if (calActiveRecs.count(rIdx) > 0) {
                    bannedCalRecipe = true;
                }
            }
        }
        // Recalibrate Stage 0b Balanced alphas only if a recipe used during calibration was banned
        if (anyBannedThisCall && bannedCalRecipe && !recalibratedOnce &&
            req.objective == GeneratorObjectiveKind::Balanced) {
            buildAndSolveStageD1();
        }
    };

    buildAndSolveStageD1();
    eliminateStrictUngroundedCycles();

    if (st1 == MPSolver::INFEASIBLE && largeConeMode &&
        widenTier + 1 < maxWidenTiers && fwdUnreachedTargets == 0) {
        accumLpMs += absl::ToDoubleMilliseconds(absl::Now() - tLpStart);
        hasCachedBalancedCal = false;
        for (uint32_t blockedR : evalBlockedRecipesThisTier) {
            if (!excludedLargeConeRecipes[blockedR]) {
                excludedLargeConeRecipes[blockedR] = 1;
                ++totalBlockedEvalPruned;
            }
        }
        priorTierFailedInLp = true;
        continue;
    }

    // Post-LP Active-Byproduct Multi-Hop Recycling Enrichment (1-2 rounds, up to 4 hops):
    // Inspect the actual unconsumed excess byproducts (s_c > 0) and active demanded resources
    // (targets, active external inputs u_c > 0, and inputs of active recipes x_k > 0) from
    // Stage 1, and run a surgical multi-hop forward search to discover recycling loops that
    // Pass 3b could not reach (e.g. 2-4 hop loops on 200k-recipe packs like GTNH Platline).
    if (st1 == MPSolver::OPTIMAL) {
        auto evalCurrentBypObj = [&]() -> double {
            const size_t cn = coneResources.size();
            const size_t kn = candidates.size();
            std::vector<double> xs(kn, 0.0), us(cn, 0.0), ss(cn, 0.0);
            for (size_t k = 0; k < kn; ++k) {
                if (xVars[k] != nullptr && std::isfinite(xVars[k]->solution_value()) &&
                    xVars[k]->solution_value() > kScaledZeroEps) {
                    xs[k] = xVars[k]->solution_value();
                }
            }
            for (size_t c = 0; c < cn; ++c) {
                if (uVars[c] != nullptr && std::isfinite(uVars[c]->solution_value()) &&
                    uVars[c]->solution_value() > kScaledZeroEps) {
                    us[c] = uVars[c]->solution_value();
                }
                if (sVars[c] != nullptr && std::isfinite(sVars[c]->solution_value()) &&
                    sVars[c]->solution_value() > kScaledZeroEps) {
                    ss[c] = sVars[c]->solution_value();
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
                return result;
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
                if (uVars[c] != nullptr && uVars[c]->solution_value() > kScaledZeroEps) {
                    activeDemandRes[resIdx] = 1;
                }
                if (demandByCone[c] <= 0.0 &&
                    !isCoProductTargetRes[resIdx] &&
                    sVars[c] != nullptr && sVars[c]->solution_value() > kScaledZeroEps &&
                    !index.isRateInvariant(resIdx)) {
                    const double normEx = sVars[c]->solution_value() * resourceNormWeight(resIdx);
                    maxNormExcess = std::max(maxNormExcess, normEx);
                    activeExcessScored.emplace_back(normEx, resIdx);
                }
            }
            for (size_t k = 0; k < curCandN; ++k) {
                if (xVars[k] != nullptr && xVars[k]->solution_value() > kScaledZeroEps) {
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
                            if (sVars[c] != nullptr && sVars[c]->solution_value() > kScaledZeroEps) continue;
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
            accumPruneMs += absl::ToDoubleMilliseconds(absl::Now() - tEnrichPruneStart);
            result.stats.prune_time_ms = accumPruneMs;
            totalEnrichAdded += newRecycleRecipes.size();

            // Evaluate only the newly discovered recycling recipes and re-solve Stage D LP
            const size_t prevCandCount = candidates.size();
            const absl::Time tEnrichEvalStart = absl::Now();
            if (!evaluateRecipesBatch(newRecycleRecipes)) {
                finalizeTiming();
                return result;
            }
            accumEvalMs += absl::ToDoubleMilliseconds(absl::Now() - tEnrichEvalStart);
            result.stats.eval_time_ms = accumEvalMs;
            result.stats.final_cone_recipes = finalConeRecipes.size();
            result.stats.evaluated_candidates = candidates.size();
            result.stats.enum_expanded_candidates = enumExpandedCandidates;

            if (candidates.size() == prevCandCount) {
                break;
            }

            buildAndSolveStageD1(/*reuseBalancedCal=*/true);
            eliminateStrictUngroundedCycles();
            if (st1 != MPSolver::OPTIMAL) {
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
    break;
    } // end monotonic widening loop

    const size_t numConeRes = coneResources.size();
    const size_t numCands = candidates.size();

    if (autoOnlyFailedUnbounded) {
        result.status = GeneratorStatus::InvalidRequest;
        result.error_message =
            "Auto (co-product) targets are unbounded by the specified input caps; "
            "add a Fixed target or cap the upstream input.";
        result.stats.lp_time_ms = accumLpMs + absl::ToDoubleMilliseconds(absl::Now() - tLpStart);
        finalizeTiming();
        return result;
    }

    // Regime A Harvest Floor Lock: after Stage 1 + strict ungrounded cycle bans + enrichment
    // converge using bounded negative co-product export credits, lock a 99.99% floor on every
    // harvested co-product and re-solve Stage 1 ONCE on the purely non-negative costStage1 so
    // Stage 2, Stage 3, MILP, Polish, and Rebal stay 100% non-negative and well-conditioned.
    if (hasCoProductTargets && fixedTargetCount > 0 && !isStrictByproductStage1 &&
        st1 == MPSolver::OPTIMAL && !coProductHarvestLocked) {
        coProductFloorScaled.assign(numConeRes, 0.0);
        for (size_t c = 0; c < numConeRes; ++c) {
            if (!isCoProductTargetRes[coneResources[c]] || sVars[c] == nullptr) continue;
            const double sv = sVars[c]->solution_value();
            if (std::isfinite(sv) && sv > kScaledZeroEps) {
                coProductFloorScaled[c] = sv * (1.0 - 1e-6);
            }
        }
        for (size_t c = 0; c < numConeRes; ++c) {
            if (coProductFloorScaled[c] > 0.0 && sVars[c] != nullptr) {
                sVars[c]->SetLB(coProductFloorScaled[c]);
            }
        }
        coProductHarvestLocked = true;
        st1 = solveMinimizeStage(
            *solver, stage1Terms, stage1Obj, &stage1MaxCoeff,
            /*allowFeasTolRelaxOnInfeasible=*/false,
            /*maxTotalMs=*/0,
            /*forceFreshBasis=*/false,
            &stage1UsedRelaxedFeasTol);
    }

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

        result.stats.lp_time_ms = accumLpMs + absl::ToDoubleMilliseconds(absl::Now() - tLpStart);
        finalizeTiming();
        return result;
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
        result.stats.lp_time_ms = accumLpMs + absl::ToDoubleMilliseconds(absl::Now() - tLpStart);
        finalizeTiming();
        return result;
    }

    result.lp_primary_objective = stage1Obj;

    if (isCancelled(cancelFlag)) {
        result.status = GeneratorStatus::Cancelled;
        finalizeTiming();
        return result;
    }

    // Capture Stage 1 unscaled reduced costs before fixing/locking variables (used for lossless
    // budget-aware bound tightening in G11 Stage 3 MILP).
    const CapturedReducedCosts rcStage1 =
        captureUnscaledReducedCosts(xVars, uVars, sVars, stage1MaxCoeff, stage1Obj);

    // Snapshot verified OPTIMAL primal values (both scaled LP space and unscaled physical rates)
    // so tie-break stages and MILP warm-start / fallback always have a verified feasible solution.
    auto cleanScaledVal = [&](const MPVariable* var) -> double {
        if (!var) return 0.0;
        const double scaled = var->solution_value();
        if (!std::isfinite(scaled) || std::abs(scaled) <= kScaledZeroEps) {
            return 0.0;
        }
        return std::max(0.0, scaled);
    };

    std::vector<double> xScaledSol(numCands, 0.0);
    std::vector<double> uScaledSol(numConeRes, 0.0);
    std::vector<double> sScaledSol(numConeRes, 0.0);

    auto snapshotScaledSolution = [&]() {
        for (size_t k = 0; k < numCands; ++k) xScaledSol[k] = cleanScaledVal(xVars[k]);
        for (size_t c = 0; c < numConeRes; ++c) {
            uScaledSol[c] = cleanScaledVal(uVars[c]);
            sScaledSol[c] = cleanScaledVal(sVars[c]);
        }
    };

    auto maxMassBalanceRelResidual = [&](const std::vector<double>& xs,
                                         const std::vector<double>& us,
                                         const std::vector<double>& ss) -> double {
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
            xVars, uVars, sVars, std::max(1.0, std::abs(solver->Objective().Value())));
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
    double stage2Obj = 0.0;
    double unguardedStage2BypVal = 0.0;
    bool stage2Optimal = false;
    bool stage2UsedRelaxedFeasTol = false;
    CapturedReducedCosts rcStage2;

    const bool applyAllowWithPenaltyStage2Guard =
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

        double stage2MaxCoeff = 1.0;
        MPSolver::ResultStatus st2 = solveMinimizeStage(
            *solver, activeStage2Terms, stage2Obj, &stage2MaxCoeff,
            /*allowFeasTolRelaxOnInfeasible=*/false, /*maxTotalMs=*/1500, /*forceFreshBasis=*/false,
            &stage2UsedRelaxedFeasTol);
        if ((st2 == MPSolver::ABNORMAL || st2 == MPSolver::INFEASIBLE) && lock1.constraint != nullptr) {
            lock1.relax(1e-5, 1e-9);
            st2 = solveMinimizeStage(
                *solver, activeStage2Terms, stage2Obj, &stage2MaxCoeff,
                /*allowFeasTolRelaxOnInfeasible=*/true, /*maxTotalMs=*/1000, /*forceFreshBasis=*/true,
                &stage2UsedRelaxedFeasTol);
        }
        if ((st2 == MPSolver::ABNORMAL || st2 == MPSolver::INFEASIBLE) && lock1.constraint != nullptr) {
            lock1.relax(1e-4, 1e-7);
            st2 = solveMinimizeStage(
                *solver, activeStage2Terms, stage2Obj, &stage2MaxCoeff,
                /*allowFeasTolRelaxOnInfeasible=*/true, /*maxTotalMs=*/1000, /*forceFreshBasis=*/true,
                &stage2UsedRelaxedFeasTol);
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
                const std::vector<MPVariable*> s2ZeroVars = collectZeroVariablesByReducedCost(
                    xVars, uVars, sVars, std::max(1.0, std::abs(solver->Objective().Value())));
                lock2 = lockMinimizeStage(*solver, activeStage2Terms, stage2Obj);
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
        return result;
    }

    // Run continuous LP Stage 3 (parsimony & tie-break) as baseline / MILP warm-start hint
    double stage3Obj = 0.0;
    bool stage3UsedRelaxedFeasTol = false;
    MPSolver::ResultStatus st3 = solveMinimizeStage(
        *solver, termsPars, stage3Obj, nullptr,
        /*allowFeasTolRelaxOnInfeasible=*/false, /*maxTotalMs=*/1500, /*forceFreshBasis=*/false,
        &stage3UsedRelaxedFeasTol);
    if ((st3 == MPSolver::ABNORMAL || st3 == MPSolver::INFEASIBLE) &&
        (lock1.constraint != nullptr || lock2.constraint != nullptr ||
         !lock1.fixed_zero_vars.empty() || !lock2.fixed_zero_vars.empty())) {
        lock1.relax(1e-5, 1e-9);
        lock2.relax(1e-5, 1e-9);
        st3 = solveMinimizeStage(
            *solver, termsPars, stage3Obj, nullptr,
            /*allowFeasTolRelaxOnInfeasible=*/true, /*maxTotalMs=*/1000, /*forceFreshBasis=*/true,
            &stage3UsedRelaxedFeasTol);
    }
    if ((st3 == MPSolver::ABNORMAL || st3 == MPSolver::INFEASIBLE) &&
        (lock1.constraint != nullptr || lock2.constraint != nullptr ||
         !lock1.fixed_zero_vars.empty() || !lock2.fixed_zero_vars.empty())) {
        lock1.relax(1e-4, 1e-7);
        lock2.relax(1e-4, 1e-7);
        st3 = solveMinimizeStage(
            *solver, termsPars, stage3Obj, nullptr,
            /*allowFeasTolRelaxOnInfeasible=*/true, /*maxTotalMs=*/1000, /*forceFreshBasis=*/true,
            &stage3UsedRelaxedFeasTol);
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
    result.stats.lp_time_ms = accumLpMs + absl::ToDoubleMilliseconds(tLpEnd - tLpStart);

    // Pure-LP reference value for the primary objective (used for overhead telemetry)
    const LinearCost& relaxedPrimaryCost = isStrictByproductStage1 ? costPrimary : costStage1;
    const double lpBasePrimaryObj = isStrictByproductStage1
        ? (stage2Optimal ? stage2Obj : costPrimary.evaluate(xScaledSol, uScaledSol, sScaledSol))
        : (isDiscretePrimary ? costMach.evaluate(xScaledSol, uScaledSol, sScaledSol) : stage1Obj);
    result.lp_stage1_objective = lpBasePrimaryObj;

    if (isCancelled(cancelFlag)) {
        result.status = GeneratorStatus::Cancelled;
        finalizeTiming();
        return result;
    }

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
        const double evalPrimaryAtLp = relaxedPrimaryCost.evaluate(xScaledSol, uScaledSol, sScaledSol);
        const double primaryLockVal = std::max(isStrictByproductStage1 ? stage2Obj : stage1Obj, evalPrimaryAtLp);
        const double primaryAbsTol = std::max(
            1e-9 * std::min(1.0, relaxedPrimaryCost.maxAbsCoeff()),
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
        for (double v : relaxedPrimaryCost.x) {
            if (std::isfinite(v) && v < 0.0) { relaxedPrimaryAllNonNeg = false; break; }
        }
        if (relaxedPrimaryAllNonNeg) {
            for (double v : relaxedPrimaryCost.u) {
                if (std::isfinite(v) && v < 0.0) { relaxedPrimaryAllNonNeg = false; break; }
            }
        }
        if (relaxedPrimaryAllNonNeg) {
            for (double v : relaxedPrimaryCost.s) {
                if (std::isfinite(v) && v < 0.0) { relaxedPrimaryAllNonNeg = false; break; }
            }
        }

        // Reusable MILP builder & solver over an arbitrary surviving candidate mask.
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

        auto solveMilpSubset = [&](const std::vector<uint8_t>& subsetMask,
                                   const std::vector<double>& hintX,
                                   const std::vector<double>& hintU,
                                   const std::vector<double>& hintS,
                                   int timeLimitMs,
                                   MilpModelSize modelSize,
                                   double relativeMipGap,
                                   bool useRcBounds = true,
                                   double feasTol = 1e-8,
                                   bool safeNumerics = false) -> MilpSolveOutcome {
            MilpSolveOutcome out;
            MilpSolverChoice milpChoice =
                createMilpSolver("ProductionGeneratorMILP", timeLimitMs, modelSize, feasTol, safeNumerics);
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
                    k < relaxedPrimaryCost.x.size() &&
                    relaxedPrimaryCost.x[k] > 0.0 && std::isfinite(relaxedPrimaryCost.x[k])) {
                    xUbK = std::min(xUbK, (primaryBudgetUb * 1.02) / relaxedPrimaryCost.x[k]);
                }
                xUbK = std::max(xUbK, std::max(1e-9, hx * 1.001));
                nMaxK = std::max(nMaxK, std::ceil(mf * xUbK + 1.0));
                xUbMilp[k] = xUbK;
                xUbLocal[k] = xUbK / colLocalScale[k];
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
                        const double scaledUb = std::isfinite(ub) ? (ub / rSc) : kInf;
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
                const double scaledSub = std::isfinite(sub) ? std::max(scaledSLb, sub / rSc) : kInf;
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
                        row->SetCoefficient(mx[k], coeff * (colLocalScale[k] * invRow));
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

            // Candidate discrete linking constraints (row-normalized to [-1, 1])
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
                    if (xUbLocal[k] >= 1e-7) {
                        actRow->SetCoefficient(mx[k], 1.0 / xUbLocal[k]);
                        actRow->SetCoefficient(my[k], -1.0);
                    } else {
                        constexpr double kMaxActRowScale = 1e7;
                        const double s = std::min(1.0 / std::max(1e-18, xUbLocal[k]), kMaxActRowScale);
                        actRow->SetCoefficient(mx[k], s);
                        actRow->SetCoefficient(my[k], -xUbLocal[k] * s);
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
                    milp, relaxedPrimaryCost, mx, mu, ms, primaryBudgetUb,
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
                            const double term = std::min(costPower.x[k] * wPowerMilp, maxMilpPowerTerm);
                            mObj->SetCoefficient(mx[k], mObj->GetCoefficient(mx[k]) + term * colLocalScale[k]);
                        }
                    }
                } else if (req.objective == GeneratorObjectiveKind::MinimizeRawInputs && !costPower.empty()) {
                    const double wRawPwrMilp =
                        0.10 * std::max(1.0, lpEffMachines / avgMachPerNode) / std::max(1.0, lpPowerVal);
                    const double maxMilpPowerTerm = 1e6 * std::max(1.0, lpBuiltMachines);
                    for (size_t k = 0; k < numCands; ++k) {
                        if (candidates[k].is_disposal) continue;
                        if (mx[k] != nullptr && costPower.x[k] > 0.0 && std::isfinite(costPower.x[k])) {
                            const double term = std::min(costPower.x[k] * wRawPwrMilp, maxMilpPowerTerm);
                            mObj->SetCoefficient(mx[k], mObj->GetCoefficient(mx[k]) + term * colLocalScale[k]);
                        }
                    }
                }
                const double primaryScale = std::max(1.0, std::abs(primaryLockVal));
                addLinearToObj(relaxedPrimaryCost, 1e-3 / primaryScale);
                if (wBypMilp > 0.0) {
                    addLinearToObj(costByp, wBypMilp);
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
                            *snapLp, relaxedPrimaryCost, sx, su, ss, primaryBudgetUb,
                            &colLocalScale, &rowLocalScale, &rowLocalScale);
                    }
                    if (lockStage2ByproductsAtZeroTau) {
                        addLinearUpperBoundRow(
                            *snapLp, costByp, sx, su, ss, unguardedStage2BypVal + stage2BypTol + extraRelax,
                            &colLocalScale, &rowLocalScale, &rowLocalScale);
                    }
                    LpTerms snapTerms;
                    const LinearCost& snapBaseCost = isDiscretePrimary ? costMach : relaxedPrimaryCost;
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
                        ? (1.0 / std::max(ub, maxAbs * 1e-7))
                        : (1.0 / maxAbs);
                    double lhs = 0.0;
                    for (size_t k = 0; k < lc.x.size() && k < numCands; ++k) {
                        if (mx[k] != nullptr && std::isfinite(lc.x[k]) && lc.x[k] != 0.0) {
                            const double sc = (lc.x[k] * colLocalScale[k]) * invScale;
                            if (std::abs(sc) > 1e-12) lhs += sc * hXLocal[k];
                        }
                    }
                    for (size_t c = 0; c < lc.u.size() && c < numConeRes; ++c) {
                        if (mu[c] != nullptr && std::isfinite(lc.u[c]) && lc.u[c] != 0.0) {
                            const double sc = (lc.u[c] * rowLocalScale[c]) * invScale;
                            if (std::abs(sc) > 1e-12) lhs += sc * hULocal[c];
                        }
                    }
                    for (size_t c = 0; c < lc.s.size() && c < numConeRes; ++c) {
                        if (ms[c] != nullptr && std::isfinite(lc.s[c]) && lc.s[c] != 0.0) {
                            const double sc = (lc.s[c] * rowLocalScale[c]) * invScale;
                            if (std::abs(sc) > 1e-12) lhs += sc * hSLocal[c];
                        }
                    }
                    return lhs <= ub * invScale + hintTol;
                };
                if (hintOk && isStrictByproductStage1) {
                    hintOk = checkBudgetHint(costByp, stage1Obj + strictBypTol + extraRelax);
                }
                if (hintOk && useRelaxedBudget) {
                    hintOk = checkBudgetHint(relaxedPrimaryCost, primaryBudgetUb);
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

            // Dynamic node-aware MIP gap: cap relative gap so a large objective magnitude
            // (e.g. 7,000+ machines) cannot swallow an entire unnecessary duplicate node.
            const double nodeWeightEst =
                (req.objective == GeneratorObjectiveKind::MinimizeNodes)
                    ? 1.0
                    : (req.objective == GeneratorObjectiveKind::MinimizeMachines
                           ? (useIntegerBuiltVars ? 0.25 : 1.10)
                           : std::max(0.5, lambda));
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
            const double effectiveMipGap = std::clamp(
                std::min(relativeMipGap, (0.5 * nodeWeightEst) / std::max(1.0, hintObjEst)),
                1e-6, 0.5);

            MPSolverParameters mipParams;
            mipParams.SetDoubleParam(
                MPSolverParameters::RELATIVE_MIP_GAP,
                effectiveMipGap);
            out.status = milp.Solve(mipParams);

            if (out.status == MPSolver::OPTIMAL || out.status == MPSolver::FEASIBLE) {
                out.obj_value = milp.Objective().Value();
                out.active_support.assign(numCands, 0);
                out.trickle_support.assign(numCands, 0);
                out.built_cap.assign(numCands, 0.0);
                out.x_scaled.assign(numCands, 0.0);
                out.u_scaled.assign(numConeRes, 0.0);
                out.s_scaled.assign(numConeRes, 0.0);

                auto unscaleLocalVar = [&](const MPVariable* v, double scale) -> double {
                    if (!v) return 0.0;
                    const double raw = v->solution_value();
                    if (!std::isfinite(raw) || raw <= 0.0) return 0.0;
                    const double val = raw * scale;
                    return (val <= kScaledZeroEps && raw <= kScaledZeroEps) ? 0.0 : val;
                };

                for (size_t k = 0; k < numCands; ++k) {
                    if (mx[k] == nullptr) continue;
                    const double yv = (my[k] != nullptr) ? my[k]->solution_value() : 1.0;
                    const double rawXv = mx[k]->solution_value();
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
                            const double nRounded = std::round(std::max(0.0, mn[k]->solution_value()));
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
        const double initFeasTol = std::clamp(std::max(1e-8, hintRes * 10.0), 1e-8, 1e-5);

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
            bestOut = solveMilpSubset(
                survivesX, xScaledSol, uScaledSol, sScaledSol,
                req.milp_time_limit_ms, singleSize, req.milp_relative_gap,
                prevRcBounds, prevFeasTol, prevSafeNum);
            if (needsMilpRetry(bestOut.status) && !isCancelled(cancelFlag) && remSingleMs() >= 100) {
                const bool safeNum = (bestOut.status == MPSolver::ABNORMAL);
                prevRcBounds = false;
                prevSafeNum = safeNum;
                bestOut = solveMilpSubset(
                    survivesX, xScaledSol, uScaledSol, sScaledSol,
                    remSingleMs(), singleSize, req.milp_relative_gap,
                    prevRcBounds, prevFeasTol, prevSafeNum);
            }
            if (needsMilpRetry(bestOut.status) && !isCancelled(cancelFlag) && remSingleMs() >= 100 &&
                (1e-6 > prevFeasTol || !prevSafeNum)) {
                prevFeasTol = std::max(prevFeasTol, 1e-6);
                prevRcBounds = false;
                prevSafeNum = true;
                bestOut = solveMilpSubset(
                    survivesX, xScaledSol, uScaledSol, sScaledSol,
                    remSingleMs(), singleSize, req.milp_relative_gap,
                    prevRcBounds, prevFeasTol, prevSafeNum);
            }
            if (needsMilpRetry(bestOut.status) && !isCancelled(cancelFlag) && remSingleMs() >= 100 &&
                1e-5 > prevFeasTol) {
                prevFeasTol = 1e-5;
                prevRcBounds = false;
                prevSafeNum = true;
                bestOut = solveMilpSubset(
                    survivesX, xScaledSol, uScaledSol, sScaledSol,
                    remSingleMs(), singleSize, req.milp_relative_gap,
                    prevRcBounds, prevFeasTol, prevSafeNum);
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
            const size_t lpActiveCount = static_cast<size_t>(lpActiveNodes);
            const size_t minAltSlots = (lpActiveCount >= 200)
                ? 16
                : std::clamp<size_t>(lpActiveCount / 8 + 16, 16, 48);
            const size_t rawStage1Cap = std::clamp<size_t>(lpActiveCount * 2 + 32, 96, 120);
            const size_t stage1MaxBin = std::min<size_t>(
                std::max<size_t>(360, lpActiveCount),
                std::max(rawStage1Cap, lpActiveCount + minAltSlots));
            const std::vector<uint8_t> subset1 = selectNarrowedMilpSubset(
                xScaledSol, uScaledSol, sScaledSol, stage1MaxBin, /*topKDirect=*/3, /*topKMultiStep=*/1);

            const int stage1BudgetMs = std::min(
                req.milp_time_limit_ms,
                std::max(300, (req.milp_time_limit_ms * 60) / 100));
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
            MilpSolveOutcome out1 = solveMilpSubset(
                subset1, xScaledSol, uScaledSol, sScaledSol,
                stage1BudgetMs, MilpModelSize::Narrowed, twoStageGap,
                prevRcBounds, prevFeasTol, prevSafeNum);
            if (needsMilpRetry(out1.status) && !isCancelled(cancelFlag) && remStage1Ms() >= 100) {
                const bool safeNum = (out1.status == MPSolver::ABNORMAL);
                prevRcBounds = false;
                prevSafeNum = safeNum;
                out1 = solveMilpSubset(
                    subset1, xScaledSol, uScaledSol, sScaledSol,
                    remStage1Ms(), MilpModelSize::Narrowed, twoStageGap,
                    prevRcBounds, prevFeasTol, prevSafeNum);
            }
            if (needsMilpRetry(out1.status) && !isCancelled(cancelFlag) && remStage1Ms() >= 100 &&
                (1e-6 > prevFeasTol || !prevSafeNum)) {
                prevFeasTol = std::max(prevFeasTol, 1e-6);
                prevRcBounds = false;
                prevSafeNum = true;
                out1 = solveMilpSubset(
                    subset1, xScaledSol, uScaledSol, sScaledSol,
                    remStage1Ms(), MilpModelSize::Narrowed, twoStageGap,
                    prevRcBounds, prevFeasTol, prevSafeNum);
            }
            if (needsMilpRetry(out1.status) && !isCancelled(cancelFlag) && remStage1Ms() >= 100 &&
                1e-5 > prevFeasTol) {
                prevFeasTol = 1e-5;
                prevRcBounds = false;
                prevSafeNum = true;
                out1 = solveMilpSubset(
                    subset1, xScaledSol, uScaledSol, sScaledSol,
                    remStage1Ms(), MilpModelSize::Narrowed, twoStageGap,
                    prevRcBounds, prevFeasTol, prevSafeNum);
            }
            if (out1.status == MPSolver::NOT_SOLVED && !isCancelled(cancelFlag)) {
                const int elapsed = static_cast<int>(std::ceil(absl::ToDoubleMilliseconds(absl::Now() - tMilpStart)));
                const int remTotalMs = req.milp_time_limit_ms - elapsed;
                if (remTotalMs >= 150) {
                    out1 = solveMilpSubset(
                        subset1, xScaledSol, uScaledSol, sScaledSol,
                        remTotalMs, MilpModelSize::Narrowed, twoStageGap,
                        /*useRcBounds=*/false,
                        /*feasTol=*/std::max(initFeasTol, 1e-6),
                        /*safeNumerics=*/true);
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
                    const size_t stage2Cap =
                        (req.objective == GeneratorObjectiveKind::MinimizeMachines) ? 128 : 132;
                    const size_t rawStage2Cap = (bestOut.status == MPSolver::OPTIMAL)
                        ? std::clamp<size_t>(s1ActiveCount * 2 + 40, 96, stage2Cap)
                        : std::clamp<size_t>(s1ActiveCount * 2 + 16, 80, 108);
                    const size_t s2MinAlt = (s1ActiveCount >= 200)
                        ? 16
                        : std::clamp<size_t>(s1ActiveCount / 8 + 16, 16, 48);
                    const size_t stage2MaxBin = std::min<size_t>(
                        std::max<size_t>(360, s1ActiveCount),
                        std::max(rawStage2Cap, s1ActiveCount + s2MinAlt));
                    const std::vector<uint8_t> subset2 = selectNarrowedMilpSubset(
                        bestOut.x_scaled, bestOut.u_scaled, bestOut.s_scaled,
                        stage2MaxBin, /*topKDirect=*/4, /*topKMultiStep=*/2);
                    size_t newBinaries = 0;
                    for (size_t k = 0; k < numCands; ++k) {
                        if (subset2[k] && !subset1[k]) ++newBinaries;
                    }
                    if (newBinaries > 0) {
                        const int stage2BudgetMs = std::min(remMs, std::max(200, req.milp_time_limit_ms / 3));
                        MilpSolveOutcome out2 = solveMilpSubset(
                            subset2, bestOut.x_scaled, bestOut.u_scaled, bestOut.s_scaled,
                            stage2BudgetMs, MilpModelSize::Narrowed, twoStageGap);
                        if (out2.status == MPSolver::OPTIMAL || out2.status == MPSolver::FEASIBLE) {
                            const double budgetLimit =
                                (primaryLockVal + primaryBudgetDelta) * (1.0 + 1e-3) + 1e-6;
                            const bool out2BudgetOk = !useRelaxedBudget ||
                                (relaxedPrimaryCost.evaluate(out2.x_scaled, out2.u_scaled, out2.s_scaled) <= budgetLimit);
                            if (out2BudgetOk &&
                                (out2.obj_value < bestOut.obj_value - 1e-6 ||
                                 (out2.status == MPSolver::OPTIMAL && bestOut.status != MPSolver::OPTIMAL))) {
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

            // Post-MILP Parallel Duplicate Collapse Pass (< 2 ms):
            // If MIP gap or time-limit termination left redundant parallel candidates producing
            // the same output resource(s), greedily drop any removable duplicate whose removal
            // keeps all budget/stage-lock rows feasible and strictly improves the discrete score.
            {
                std::vector<uint32_t> activeOutProdCount(numConeRes, 0);
                std::vector<uint32_t> activeInConsCount(numConeRes, 0);
                for (size_t k = 0; k < numCands; ++k) {
                    if (!activeSupport[k]) continue;
                    for (const auto& [resIdx, amt] : candidates[k].in_amounts) {
                        if (amt > kZeroEps) {
                            ++activeInConsCount[static_cast<size_t>(resToConeSlot[resIdx])];
                        }
                    }
                    if (candidates[k].is_disposal) continue;
                    for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
                        if (amt > kZeroEps) {
                            ++activeOutProdCount[static_cast<size_t>(resToConeSlot[resIdx])];
                        }
                    }
                }
                auto isRemovableDuplicate = [&](size_t k) -> bool {
                    if (!activeSupport[k] || candidates[k].is_disposal) return false;
                    if (candidates[k].out_amounts.empty()) return false;
                    bool sharesAnyOutput = false;
                    bool allOutputsDeadEndExcess = true;
                    for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
                        if (amt <= kZeroEps) continue;
                        const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                        const bool outputUnneeded =
                            (demandByCone[c] <= 0.0 &&
                             !(c < coProductFloorScaled.size() && coProductFloorScaled[c] > 0.0) &&
                             activeInConsCount[c] == 0);
                        if (!outputUnneeded) {
                            allOutputsDeadEndExcess = false;
                        }
                        const bool otherProd = (activeOutProdCount[c] >= 2);
                        const bool extAvail =
                            hasExternalVar[c] &&
                            !(orphanGuardActive && c < orphanZeroLocked.size() && orphanZeroLocked[c]);
                        if (otherProd) {
                            sharesAnyOutput = true;
                        } else if (!extAvail && !outputUnneeded) {
                            return false;
                        }
                    }
                    return sharesAnyOutput || allOutputsDeadEndExcess;
                };

                std::vector<size_t> dupOrder;
                for (size_t k = 0; k < numCands; ++k) {
                    if (isRemovableDuplicate(k)) {
                        dupOrder.push_back(k);
                    }
                }
                if (!dupOrder.empty()) {
                    std::sort(dupOrder.begin(), dupOrder.end(), [&](size_t a, size_t b) {
                        const double ma = candMachFactor[a] * xMilpScaled[a];
                        const double mb = candMachFactor[b] * xMilpScaled[b];
                        if (std::abs(ma - mb) > 1e-9) return ma < mb;
                        return a < b;
                    });

                    const double machRef = std::max(1.0, lpBuiltMachines);
                    const double invAvgMach = 1.0 / avgMachPerNode;
                    const double primaryScale = std::max(1.0, std::abs(primaryLockVal));
                    auto evalDiscreteScore = [&](const std::vector<double>& xs,
                                                 const std::vector<double>& us,
                                                 const std::vector<double>& ss,
                                                 double& outBuilt,
                                                 size_t& outNodes) -> double {
                        outBuilt = 0.0;
                        outNodes = 0;
                        double effMach = 0.0;
                        double prefWeighted = 0.0;
                        double nonDispScore = 0.0;
                        for (size_t k = 0; k < numCands; ++k) {
                            const double mVal = candMachFactor[k] * xs[k];
                            const double flowVal = (xs[k] * candScale[k]) * candMaxPortAmt[k];
                            if (mVal <= 1e-6 && flowVal <= 1e-6) continue;
                            ++outNodes;
                            outBuilt += std::max(1.0, std::ceil(std::max(0.0, mVal - 1e-5)));
                            effMach += mVal;
                            prefWeighted += candPrefPenalty[k];
                            const double yW = candidates[k].is_disposal
                                ? 0.55
                                : (lambda * candidates[k].complexity_weight);
                            const double mW = candidates[k].is_disposal ? (0.1 * invAvgMach) : invAvgMach;
                            nonDispScore += (yW + 1e-3 * candPrefPenalty[k]) + mVal * mW;
                        }
                        const double bypVal = costByp.evaluate(xs, us, ss);
                        if (req.objective == GeneratorObjectiveKind::MinimizeNodes) {
                            const double wM = std::clamp(0.05 / machRef, 1e-5, 0.01);
                            return static_cast<double>(outNodes) + wM * effMach +
                                   1e-4 * prefWeighted + wBypMilp * bypVal;
                        }
                        if (req.objective == GeneratorObjectiveKind::MinimizeMachines) {
                            const double wM = std::clamp(0.02 / machRef, 1e-5, 0.005);
                            return outBuilt + 0.25 * static_cast<double>(outNodes) +
                                   wM * effMach + 1e-4 * prefWeighted + wBypMilp * bypVal;
                        }
                        const double primVal = relaxedPrimaryCost.evaluate(xs, us, ss);
                        return nonDispScore + (1e-3 / primaryScale) * primVal + wBypMilp * bypVal;
                    };

                    double curBuilt = 0.0;
                    size_t curNodes = 0;
                    double curScore = evalDiscreteScore(
                        xMilpScaled, uMilpScaled, sMilpScaled, curBuilt, curNodes);

                    size_t trialBudget = 24;
                    for (size_t dropK : dupOrder) {
                        if (trialBudget == 0 || isCancelled(cancelFlag)) break;
                        if (!isRemovableDuplicate(dropK)) continue;
                        --trialBudget;

                        auto trial = createGlopSolver("ProductionGeneratorCollapse");
                        std::vector<MPVariable*> tx(numCands, nullptr);
                        for (size_t k = 0; k < numCands; ++k) {
                            if (!activeSupport[k] || k == dropK) continue;
                            tx[k] = trial->MakeNumVar(0.0, kInf, "tx_" + std::to_string(k));
                        }
                        std::vector<MPVariable*> tu(numConeRes, nullptr);
                        std::vector<MPVariable*> ts(numConeRes, nullptr);
                        for (size_t c = 0; c < numConeRes; ++c) {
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
                        for (size_t c = 0; c < numConeRes; ++c) {
                            const double rhs = demandByCone[c] / resScale[c];
                            MPConstraint* row = trial->MakeRowConstraint(rhs, rhs);
                            if (tu[c] != nullptr) row->SetCoefficient(tu[c], 1.0);
                            for (const auto& [k, coeff] : rowNetTerms[c]) {
                                if (tx[k] != nullptr) row->SetCoefficient(tx[k], coeff);
                            }
                            row->SetCoefficient(ts[c], -1.0);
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
                            addLinearUpperBoundRow(
                                *trial, relaxedPrimaryCost, tx, tu, ts, primaryLockVal + primaryBudgetDelta);
                        }
                        if (lockStage2ByproductsAtZeroTau) {
                            addLinearUpperBoundRow(*trial, costByp, tx, tu, ts, unguardedStage2BypVal + stage2BypTol);
                        }

                        const LinearCost& trialCost = useRelaxedBudget ? relaxedPrimaryCost : costMach;
                        const LpTerms tTerms = bindLinearCost(trialCost, tx, tu, ts);
                        double tObj = 0.0;
                        if (tTerms.empty() ||
                            solveMinimizeStage(*trial, tTerms, tObj, nullptr,
                                               /*allowFeasTolRelaxOnInfeasible=*/true) != MPSolver::OPTIMAL) {
                            continue;
                        }
                        std::vector<double> trialX(numCands, 0.0);
                        std::vector<double> trialU(numConeRes, 0.0);
                        std::vector<double> trialS(numConeRes, 0.0);
                        for (size_t k = 0; k < numCands; ++k) trialX[k] = cleanScaledVal(tx[k]);
                        for (size_t c = 0; c < numConeRes; ++c) {
                            trialU[c] = cleanScaledVal(tu[c]);
                            trialS[c] = cleanScaledVal(ts[c]);
                        }

                        double trialBuilt = 0.0;
                        size_t trialNodes = 0;
                        const double trialScore =
                            evalDiscreteScore(trialX, trialU, trialS, trialBuilt, trialNodes);
                        const bool builtOk =
                            (req.objective != GeneratorObjectiveKind::MinimizeMachines) ||
                            (trialBuilt <= curBuilt + 1e-6);
                        if (trialNodes < curNodes && builtOk && trialScore < curScore - 1e-6) {
                            for (size_t k = 0; k < numCands; ++k) {
                                const double mVal = candMachFactor[k] * trialX[k];
                                const double flowVal = (trialX[k] * candScale[k]) * candMaxPortAmt[k];
                                const bool nowActive = (mVal > 1e-6 || flowVal > 1e-6);
                                if (activeSupport[k] && !nowActive) {
                                    activeSupport[k] = 0;
                                    builtCap[k] = 0.0;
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
                                } else if (nowActive && std::isfinite(builtCap[k])) {
                                    builtCap[k] = std::max(1.0, std::ceil(std::max(0.0, mVal - 1e-5)));
                                }
                            }
                            xMilpScaled = std::move(trialX);
                            uMilpScaled = std::move(trialU);
                            sMilpScaled = std::move(trialS);
                            curBuilt = trialBuilt;
                            curNodes = trialNodes;
                            curScore = trialScore;
                        }
                    }
                }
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
                if (isStrictByproductStage1) {
                    addLinearUpperBoundRow(*polish, costByp, px, pu, ps, stage1Obj + strictBypTol);
                }
                if (useRelaxedBudget && enforcePrimaryBudget) {
                    addLinearUpperBoundRow(*polish, relaxedPrimaryCost, px, pu, ps, primaryLockVal + primaryBudgetDelta);
                }
                if (lockStage2ByproductsAtZeroTau) {
                    addLinearUpperBoundRow(*polish, costByp, px, pu, ps, unguardedStage2BypVal + stage2BypTol);
                }

                // Lexicographic polish stages: exact primary -> byproducts -> fractional parsimony
                std::vector<const LinearCost*> polishStages;
                if (useRelaxedBudget) {
                    polishStages.push_back(&relaxedPrimaryCost);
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
                    if ((pst == MPSolver::ABNORMAL || pst == MPSolver::INFEASIBLE) && !polLocks.empty()) {
                        for (const auto& lk : polLocks) lk.relax(1e-5, 1e-9);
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
                    const double polPrimary = relaxedPrimaryCost.evaluate(xPolScaled, uPolScaled, sPolScaled);
                    const double budgetLimit =
                        (primaryLockVal + primaryBudgetDelta) * (1.0 + 1e-3) + 1e-6;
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
                    const double polPrimary = relaxedPrimaryCost.evaluate(xPolScaled, uPolScaled, sPolScaled);
                    const double budgetLimit =
                        (primaryLockVal + primaryBudgetDelta) * (1.0 + 1e-3) + 1e-6;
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
                    const double polPrimary = relaxedPrimaryCost.evaluate(xPolScaled, uPolScaled, sPolScaled);
                    const double budgetLimit =
                        (primaryLockVal + primaryBudgetDelta) * (1.0 + 1e-3) + 1e-6;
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
                    const double polPrimary = relaxedPrimaryCost.evaluate(xPolScaled, uPolScaled, sPolScaled);
                    const double budgetLimit =
                        (primaryLockVal + primaryBudgetDelta) * (1.0 + 1e-3) + 1e-6;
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
                    const double dbgPolPrim = relaxedPrimaryCost.evaluate(xPolScaled, uPolScaled, sPolScaled);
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
        : relaxedPrimaryCost.evaluate(xScaledSol, uScaledSol, sScaledSol);
    result.lp_primary_objective = finalPrimaryObj;
    const double primaryRefScale = std::max(1e-30, relaxedPrimaryCost.maxAbsCoeff());
    if (!isDiscretePrimary && lpBasePrimaryObj > 1e-12 * primaryRefScale) {
        result.primary_overhead_pct =
            std::max(0.0, ((finalPrimaryObj - lpBasePrimaryObj) / lpBasePrimaryObj) * 100.0);
    }

    // Convert scaled primal values to physical rates (crafts/s and resource/s)
    std::vector<double> xSol(numCands, 0.0);
    std::vector<double> uSol(numConeRes, 0.0);
    std::vector<double> sSol(numConeRes, 0.0);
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

    // Strip only true numerical feasibility dust so degenerate simplex/MIP noise never spawns
    // phantom 0-machine nodes, while never stripping legitimate trace-rate catalyst/fuel recipes
    // or ResourceSources that an active recipe still consumes.
    auto stripDustFlow = [&]() {
        std::vector<double> grossFlowByCone(numConeRes, 0.0);
        for (size_t c = 0; c < numConeRes; ++c) {
            grossFlowByCone[c] =
                demandByCone[c] + (isCoProductTargetRes[coneResources[c]] ? sSol[c] : 0.0);
        }
        for (size_t k = 0; k < numCands; ++k) {
            if (xSol[k] <= 0.0) continue;
            for (const auto& [resIdx, amt] : candidates[k].in_amounts) {
                grossFlowByCone[static_cast<size_t>(resToConeSlot[resIdx])] += amt * xSol[k];
            }
            for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
                grossFlowByCone[static_cast<size_t>(resToConeSlot[resIdx])] += amt * xSol[k];
            }
        }

        for (size_t k = 0; k < numCands; ++k) {
            if (xSol[k] <= 0.0) continue;
            const double mVal = xSol[k] * candidates[k].craft_time_s;
            const double maxFlow = xSol[k] * candMaxPortAmt[k];
            if (mVal <= kZeroEps && maxFlow <= kZeroEps) {
                xSol[k] = 0.0;
                continue;
            }
            if (candidates[k].is_disposal &&
                req.byproduct_policy != GeneratorByproductPolicy::ForbidExcess &&
                mVal < 1e-5) {
                double maxInGross = 1.0;
                for (const auto& [resIdx, _] : candidates[k].in_amounts) {
                    maxInGross = std::max(maxInGross, grossFlowByCone[static_cast<size_t>(resToConeSlot[resIdx])]);
                }
                if (maxFlow <= 1e-7 * std::max(1e-12, maxInGross)) {
                    xSol[k] = 0.0;
                }
                continue;
            }
            // Strip sub-micro-machine simplex dust whose flow is negligible (< 1e-7 relative, or
            // < 1e-7 absolute on non-target dust-only resources) on EVERY resource it touches, so
            // genuine trace-rate recipes carrying real demand are never dropped while phantom
            // ~1e-11-crafts/s feasibility noise cannot spawn unwired free-import nodes.
            if (mVal <= 1e-6) {
                bool allPortsNegligible = true;
                for (const auto& [resIdx, amt] : candidates[k].in_amounts) {
                    const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                    const double flow = amt * xSol[k];
                    const bool dustOnlyRes = !isTargetRes[resIdx] && grossFlowByCone[c] <= 1e-7;
                    if (!dustOnlyRes && flow > 1e-7 * std::max(1e-12, grossFlowByCone[c])) {
                        allPortsNegligible = false;
                        break;
                    }
                }
                if (allPortsNegligible) {
                    for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
                        const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                        const double flow = amt * xSol[k];
                        const bool dustOnlyRes = !isTargetRes[resIdx] && grossFlowByCone[c] <= 1e-7;
                        if (!dustOnlyRes && flow > 1e-7 * std::max(1e-12, grossFlowByCone[c])) {
                            allPortsNegligible = false;
                            break;
                        }
                    }
                }
                if (allPortsNegligible) {
                    xSol[k] = 0.0;
                }
            }
        }
    };
    stripDustFlow();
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
        return result;
    }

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
                if (mc.form == gamedata::MetricFormKind::PerMachine && std::isfinite(mc.coeff)) {
                    outCand.metric_per_craft[mc.metric_id] = mc.coeff * outCand.craft_time_s;
                } else if (mc.form == gamedata::MetricFormKind::PerCraft && std::isfinite(mc.coeff)) {
                    outCand.metric_per_craft[mc.metric_id] = mc.coeff;
                }
            }
            return true;
        };

        // Check material-stoichiometry proportionality, permitting rate_invariant input ports
        // (e.g. GTNH eu_in in power_mode=both/resource or Mindustry power) to decrease when
        // downsizing an overclocked machine to a lower voltage tier (or increase within a bounded
        // simplicity budget in Balanced mode to resolve integer tick-truncation artifacts).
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
            // Every input of alt must exist in cur (never introduce a brand-new input port).
            for (const auto& [resIdx, altAmt] : alt.in_amounts) {
                if (cur.in_amounts.find(resIdx) == cur.in_amounts.end()) {
                    return false;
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

        auto metricPerSec = [&](const EvaluatedCandidate& c, double craftsPerS) -> double {
            if (!rightSizeMetricId.empty()) {
                auto it = c.metric_per_craft.find(rightSizeMetricId);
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
            for (const auto& lm : index.m_linearMetrics) {
                auto it = c.metric_per_craft.find(lm.metric_id);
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
            if (compatMachines.size() <= 1 && !curHasAutoEnum) continue;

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
                        const bool lowerMet = altMetPerS < bestPrimaryMet * (1.0 - 1e-6) - 1e-9;
                        const bool sameMet =
                            std::abs(altMetPerS - bestPrimaryMet) <= 1e-6 * std::max(1.0, bestPrimaryMet) + 1e-9;
                        if (altWellSized != bestWellSized) {
                            strictlyBetter = altWellSized;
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
            stripDustFlow();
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
                    stripDustFlow();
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
                    stripDustFlow();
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

    // ------------------------------------------------------------------------
    // 4. Stage F — Graph Synthesis, Spanning-Forest Wiring, WYSIWYG & Layout
    // ------------------------------------------------------------------------
    const absl::Time tSynthStart = absl::Now();

    auto previewGraph = std::make_unique<FactoryGraph>(pkg);
    previewGraph->setRateUnit(displayUnit);
    previewGraph->setDisplayPrecision(req.display_precision);

    // Mirror active project globals
    if (storedGlobals != nullptr) {
        for (const auto& [gid, val] : *storedGlobals) {
            previewGraph->setGlobalParam(gid, val);
        }
    } else {
        for (const auto& gdef : pkg->globals) {
            auto it = globals.resolved_values.find(gdef.id);
            if (it != globals.resolved_values.end()) {
                previewGraph->setGlobalParam(gdef.id, it->second);
            }
        }
    }
    for (const std::string& pm : preferredMachines) {
        previewGraph->setMachinePreferred(pm, true);
    }

    // 4.1 Create active recipe nodes in deterministic order
    struct ActiveNodeInfo {
        size_t cand_idx = 0;
        uint64_t node_id = static_cast<uint64_t>(-1);
        double lp_crafts = 0.0;
        double lp_machines = 0.0;
        bool pinned_limit = false;
        bool pinned_target = false;
    };
    std::vector<ActiveNodeInfo> activeNodes;

    for (size_t k = 0; k < numCands; ++k) {
        if (xSol[k] <= 0.0) continue;
        const auto& cand = candidates[k];
        const gamedata::Recipe& rec = pkg->recipes[cand.recipe_idx];

        const uint64_t nid = previewGraph->addNodeWithParams(rec.name, rec.id, cand.machine_id, cand.params);

        // If this is an extractor for a finite-capped raw resource, pin the cap if single-extractor
        if (cand.is_extractor) {
            for (const auto& [resIdx, amt] : cand.out_amounts) {
                if (!inputUnlimited[resIdx] && availInput[resIdx]) {
                    const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
                    const double expectedRate = amt * xSol[k];
                    const double capToSet = (extractorsByCone[c].size() == 1)
                        ? inputCap[resIdx]
                        : expectedRate;
                    for (const auto& pe : cand.ports) {
                        if (!pe.is_input && pe.res_idx == resIdx) {
                            if (Port* p = previewGraph->getPortBySlot(nid, pe.slot_key)) {
                                previewGraph->setPortConstraint(p->id, capToSet, ConstraintMode::LIMIT);
                            }
                            break;
                        }
                    }
                }
            }
        }

        activeNodes.push_back(ActiveNodeInfo{
            k, nid, xSol[k], xSol[k] * cand.craft_time_s, false, false
        });
    }

    // 4.2 Create external ResourceSource terminals
    struct ActiveSourceInfo {
        size_t cone_slot = 0;
        uint32_t res_idx = 0;
        uint64_t node_id = static_cast<uint64_t>(-1);
        uint64_t port_id = static_cast<uint64_t>(-1);
        double lp_rate = 0.0;
        bool pinned_limit = false;
        bool pinned_target = false;
    };
    std::vector<ActiveSourceInfo> activeSources;

    for (size_t c = 0; c < numConeRes; ++c) {
        if (uSol[c] <= 1e-12) continue;
        const uint32_t resIdx = coneResources[c];
        const std::string& rid = pkg->resources[resIdx].id;
        const uint64_t srcId = previewGraph->addVirtualNode(NodeKind::ResourceSource, rid);
        const Node* srcNode = previewGraph->getNode(srcId);
        uint64_t outPid = (srcNode && !srcNode->output_ports.empty())
            ? srcNode->output_ports.front()
            : static_cast<uint64_t>(-1);

        if (outPid != static_cast<uint64_t>(-1) && !inputUnlimited[resIdx]) {
            bool setViaExpr = false;
            if (const GeneratorInputSpec* uspec = userInputSpec[resIdx];
                uspec != nullptr && !uspec->limit_expr.empty()) {
                if (auto parsed = evaluateRateExprToCanonical(*pkg, rid, uspec->limit_expr, uspec->limit_unit);
                    parsed.has_value() && std::abs(*parsed - inputCap[resIdx]) <= 1e-6 * std::max(1.0, inputCap[resIdx])) {
                    previewGraph->setPortConstraintExpr(outPid, uspec->limit_expr, uspec->limit_unit, ConstraintMode::LIMIT);
                    setViaExpr = true;
                }
            }
            if (!setViaExpr) {
                previewGraph->setPortConstraint(outPid, inputCap[resIdx], ConstraintMode::LIMIT);
            }
        }

        activeSources.push_back(ActiveSourceInfo{c, resIdx, srcId, outPid, uSol[c], false, false});
    }

    // 4.3 Create desired ResourceSink terminals
    struct ActiveSinkInfo {
        uint32_t res_idx = 0;
        uint64_t node_id = static_cast<uint64_t>(-1);
        uint64_t port_id = static_cast<uint64_t>(-1);
        double target_rate = 0.0;
    };
    std::vector<ActiveSinkInfo> activeSinks;

    for (const auto& t : targets) {
        const bool isCoProd = (t.mode == GeneratorTargetMode::CoProduct);
        double sinkRate = t.rate_per_s;
        if (isCoProd) {
            const int32_t slot = resToConeSlot[t.res_idx];
            sinkRate = (slot >= 0) ? sSol[static_cast<size_t>(slot)] : 0.0;
            if (sinkRate <= kZeroEps) {
                continue;
            }
        }
        const uint64_t sinkId = previewGraph->addVirtualNode(NodeKind::ResourceSink, t.res_id);
        const Node* sinkNode = previewGraph->getNode(sinkId);
        uint64_t inPid = (sinkNode && !sinkNode->input_ports.empty())
            ? sinkNode->input_ports.front()
            : static_cast<uint64_t>(-1);

        if (inPid != static_cast<uint64_t>(-1)) {
            bool setViaExpr = false;
            if (!isCoProd && t.spec_count == 1 && !t.single_rate_expr.empty()) {
                if (auto parsed = evaluateRateExprToCanonical(*pkg, t.res_id, t.single_rate_expr, t.single_rate_unit);
                    parsed.has_value() && std::abs(*parsed - sinkRate) <= 1e-6 * std::max(1.0, sinkRate)) {
                    previewGraph->setPortConstraintExpr(inPid, t.single_rate_expr, t.single_rate_unit, ConstraintMode::TARGET);
                    setViaExpr = true;
                }
            }
            if (!setViaExpr) {
                previewGraph->setPortConstraint(inPid, sinkRate, ConstraintMode::TARGET);
            }
        }

        activeSinks.push_back(ActiveSinkInfo{t.res_idx, sinkId, inPid, sinkRate});
    }

    if (previewGraph->hasDirtyNodes()) {
        previewGraph->evaluateDirtyNodes();
    }

    // 4.4 Minimum-Edge Greedy Spanning-Forest Flow Wiring (Per Resource)
    struct PortFlowBucket {
        uint64_t port_id = 0;
        uint64_t node_id = 0;
        bool is_virtual = false;
        double remaining = 0.0;
    };

    std::unordered_map<uint32_t, std::vector<PortFlowBucket>> supplyByRes;
    std::unordered_map<uint32_t, std::vector<PortFlowBucket>> demandByRes;

    constexpr double kWireFlowEps = 1e-12;
    for (const auto& an : activeNodes) {
        const auto& cand = candidates[an.cand_idx];
        for (const auto& pe : cand.ports) {
            const Port* p = previewGraph->getPortBySlot(an.node_id, pe.slot_key);
            if (!p || !p->active) continue;
            const double rate = pe.amount_per_craft * an.lp_crafts;
            if (rate <= kWireFlowEps) continue;
            PortFlowBucket b{p->id, an.node_id, false, rate};
            if (pe.is_input) {
                demandByRes[pe.res_idx].push_back(b);
            } else {
                supplyByRes[pe.res_idx].push_back(b);
            }
        }
    }
    for (const auto& as : activeSources) {
        if (as.port_id != static_cast<uint64_t>(-1) && as.lp_rate > kWireFlowEps) {
            supplyByRes[as.res_idx].push_back(PortFlowBucket{as.port_id, as.node_id, true, as.lp_rate});
        }
    }
    for (const auto& sk : activeSinks) {
        if (sk.port_id != static_cast<uint64_t>(-1) && sk.target_rate > kWireFlowEps) {
            demandByRes[sk.res_idx].push_back(PortFlowBucket{sk.port_id, sk.node_id, true, sk.target_rate});
        }
    }

    // Wire per resource in deterministic res_idx order
    for (uint32_t resIdx : coneResources) {
        auto supIt = supplyByRes.find(resIdx);
        auto demIt = demandByRes.find(resIdx);
        if (supIt == supplyByRes.end() || demIt == demandByRes.end()) continue;

        auto& supplies = supIt->second;
        auto& demands = demIt->second;

        // Step 2a: Autocatalytic self-loops on the same node
        for (auto& s : supplies) {
            if (s.remaining <= kWireFlowEps || s.is_virtual) continue;
            for (auto& d : demands) {
                if (d.remaining <= kWireFlowEps || d.node_id != s.node_id) continue;
                const double flow = std::min(s.remaining, d.remaining);
                if (flow > kWireFlowEps) {
                    if (!previewGraph->connectionExists(s.port_id, d.port_id)) {
                        previewGraph->addConnection(s.port_id, d.port_id);
                    }
                    s.remaining -= flow;
                    d.remaining -= flow;
                }
                if (s.remaining <= kWireFlowEps) break;
            }
        }

        // Step 2b: Exact-match pass (clean 1-to-1 wires, preferring non-virtual pairs over direct source->sink)
        bool matchedExact = true;
        while (matchedExact) {
            matchedExact = false;
            size_t bestSi = supplies.size();
            size_t bestDi = demands.size();
            double bestRate = -1.0;
            bool bestIsDirectVirtualPair = true;

            for (size_t si = 0; si < supplies.size(); ++si) {
                if (supplies[si].remaining <= kWireFlowEps) continue;
                for (size_t di = 0; di < demands.size(); ++di) {
                    if (demands[di].remaining <= kWireFlowEps) continue;
                    const double diff = std::abs(supplies[si].remaining - demands[di].remaining);
                    const double tol = 1e-6 * std::max(1.0, demands[di].remaining);
                    if (diff > tol) continue;

                    const bool isVirtualPair = supplies[si].is_virtual && demands[di].is_virtual;
                    const bool better =
                        (bestSi == supplies.size()) ||
                        (!isVirtualPair && bestIsDirectVirtualPair) ||
                        (isVirtualPair == bestIsDirectVirtualPair && supplies[si].remaining > bestRate + 1e-9);
                    if (better) {
                        bestSi = si;
                        bestDi = di;
                        bestRate = supplies[si].remaining;
                        bestIsDirectVirtualPair = isVirtualPair;
                    }
                }
            }

            if (bestSi < supplies.size()) {
                if (!previewGraph->connectionExists(supplies[bestSi].port_id, demands[bestDi].port_id)) {
                    previewGraph->addConnection(supplies[bestSi].port_id, demands[bestDi].port_id);
                }
                const double flow = std::min(supplies[bestSi].remaining, demands[bestDi].remaining);
                supplies[bestSi].remaining -= flow;
                demands[bestDi].remaining -= flow;
                matchedExact = true;
            }
        }

        // Step 2c: Greedy spanning-forest allocation (<= m + n - 1 wires)
        while (true) {
            size_t bestSi = supplies.size();
            for (size_t si = 0; si < supplies.size(); ++si) {
                if (supplies[si].remaining <= kWireFlowEps) continue;
                if (bestSi == supplies.size() ||
                    supplies[si].remaining > supplies[bestSi].remaining + 1e-12 ||
                    (std::abs(supplies[si].remaining - supplies[bestSi].remaining) <= 1e-12 &&
                     supplies[si].port_id < supplies[bestSi].port_id)) {
                    bestSi = si;
                }
            }
            size_t bestDi = demands.size();
            for (size_t di = 0; di < demands.size(); ++di) {
                if (demands[di].remaining <= kWireFlowEps) continue;
                if (bestDi == demands.size() ||
                    demands[di].remaining > demands[bestDi].remaining + 1e-12 ||
                    (std::abs(demands[di].remaining - demands[bestDi].remaining) <= 1e-12 &&
                     demands[di].port_id < demands[bestDi].port_id)) {
                    bestDi = di;
                }
            }
            if (bestSi == supplies.size() || bestDi == demands.size()) {
                break;
            }
            if (!previewGraph->connectionExists(supplies[bestSi].port_id, demands[bestDi].port_id)) {
                previewGraph->addConnection(supplies[bestSi].port_id, demands[bestDi].port_id);
            }
            const double flow = std::min(supplies[bestSi].remaining, demands[bestDi].remaining);
            supplies[bestSi].remaining -= flow;
            demands[bestDi].remaining -= flow;
        }
    }

    // 4.5 WYSIWYG FactorySolver Verification & Minimal Pinning Loop (G9)
    auto previewSolver = std::make_unique<FactorySolver>();
    constexpr double kWysiwygRelTol = 1e-4;

    auto evaluatePreviewError = [&]() -> std::tuple<FactorySolver::SolverResultStatus, double, double> {
        const auto sr = previewSolver->solve(*previewGraph);
        double err = 0.0;
        double sinkSatisfaction = 0.0;
        double sinkTargetSum = 0.0;
        for (const auto& an : activeNodes) {
            const Node* n = previewGraph->getNode(an.node_id);
            const double solvedM = n ? n->machine_count : 0.0;
            err = std::max(err, std::abs(solvedM - an.lp_machines) / std::max(1.0, an.lp_machines));
        }
        for (const auto& as : activeSources) {
            const Port* p = previewGraph->getPort(as.port_id);
            const double solvedR = p ? p->rate : 0.0;
            err = std::max(err, std::abs(solvedR - as.lp_rate) / std::max(1.0, as.lp_rate));
        }
        for (const auto& sk : activeSinks) {
            const Port* p = previewGraph->getPort(sk.port_id);
            const double solvedR = p ? p->rate : 0.0;
            err = std::max(err, std::abs(solvedR - sk.target_rate) / std::max(1.0, sk.target_rate));
            sinkSatisfaction += solvedR;
            sinkTargetSum += sk.target_rate;
        }
        const double satRatio = (sinkTargetSum > kZeroEps) ? (sinkSatisfaction / sinkTargetSum) : 1.0;
        return {sr.status, err, satRatio};
    };

    auto [curStatus, maxRelErr, curSatRatio] = evaluatePreviewError();
    result.stats.wysiwyg_pin_iterations = 1;
    bool verified = (curStatus == FactorySolver::SolverResultStatus::SUCCESS && maxRelErr <= kWysiwygRelTol);

    struct PreviewSolvedSnapshot {
        std::vector<std::tuple<uint64_t, double, double>> nodes; // id, crafts, machine_count
        std::vector<std::tuple<uint64_t, double, double>> ports; // id, rate, excess_rate
        std::vector<std::pair<uint64_t, double>> conns;          // id, rate
    };
    auto capturePreviewSnapshot = [&]() -> PreviewSolvedSnapshot {
        PreviewSolvedSnapshot snap;
        snap.nodes.reserve(previewGraph->getNodes().size());
        for (const Node& n : previewGraph->getNodes()) {
            snap.nodes.emplace_back(n.id, n.crafts, n.machine_count);
        }
        snap.ports.reserve(previewGraph->getPorts().size());
        for (const Port& p : previewGraph->getPorts()) {
            snap.ports.emplace_back(p.id, p.rate, p.excess_rate);
        }
        snap.conns.reserve(previewGraph->getConnections().size());
        for (const Connection& c : previewGraph->getConnections()) {
            snap.conns.emplace_back(c.id, c.rate);
        }
        return snap;
    };
    auto restorePreviewSnapshot = [&](const PreviewSolvedSnapshot& snap) {
        for (const auto& [nid, crafts, mc] : snap.nodes) {
            if (Node* n = previewGraph->getNode(nid)) {
                n->crafts = crafts;
                n->machine_count = mc;
            }
        }
        for (const auto& [pid, rate, excess] : snap.ports) {
            if (Port* p = previewGraph->getPort(pid)) {
                p->rate = rate;
                p->excess_rate = excess;
            }
        }
        for (const auto& [cid, rate] : snap.conns) {
            if (Connection* c = previewGraph->getConnection(cid)) {
                c->rate = rate;
            }
        }
    };
    bool solverOutOfSyncAfterRollback = false;

    // Helper: try applying a pin; rollback immediately if it makes FactorySolver infeasible or
    // collapses target sink satisfaction (prevents FP conflicts between PUSH and LIMIT from
    // zeroing out the graph while still allowing multi-pin convergence).
    auto tryPortPin = [&](uint64_t portId, double val, ConstraintMode mode) -> bool {
        const Port* p = previewGraph->getPort(portId);
        if (!p) return false;
        const double prevVal = p->user_constraint;
        const ConstraintMode prevMode = p->constraint_mode;
        const std::string prevExpr = p->constraint_expr;
        const gamedata::RateUnit prevUnit = p->constraint_expr_unit;
        const PreviewSolvedSnapshot snap = capturePreviewSnapshot();

        previewGraph->setPortConstraint(portId, val, mode);
        const auto [newStatus, newErr, newSat] = evaluatePreviewError();
        ++result.stats.wysiwyg_pin_iterations;

        const bool collapsed = (curSatRatio > 0.5 && newSat < 0.99 * curSatRatio - 1e-4) ||
                               (curSatRatio <= 0.5 && newSat <= curSatRatio + 1e-4 && newErr >= maxRelErr - 1e-6);
        if (newStatus == FactorySolver::SolverResultStatus::SUCCESS && !collapsed) {
            curStatus = newStatus;
            maxRelErr = newErr;
            curSatRatio = newSat;
            solverOutOfSyncAfterRollback = false;
            ++result.stats.wysiwyg_pins_added;
            return true;
        }
        // Rollback conflicting pin in O(V+E) without paying a redundant FactorySolver solve
        if (!prevExpr.empty()) {
            previewGraph->setPortConstraintExpr(portId, prevExpr, prevUnit, prevMode);
        } else {
            previewGraph->setPortConstraint(portId, prevVal, prevMode);
        }
        restorePreviewSnapshot(snap);
        solverOutOfSyncAfterRollback = true;
        return false;
    };

    auto tryNodePin = [&](uint64_t nodeId, double val, ConstraintMode mode) -> bool {
        const Node* n = previewGraph->getNode(nodeId);
        if (!n) return false;
        const double prevVal = n->machine_constraint;
        const ConstraintMode prevMode = n->machine_constraint_mode;
        const std::string prevExpr = n->machine_constraint_expr;
        const PreviewSolvedSnapshot snap = capturePreviewSnapshot();

        previewGraph->setNodeMachineConstraint(nodeId, val, mode);
        const auto [newStatus, newErr, newSat] = evaluatePreviewError();
        ++result.stats.wysiwyg_pin_iterations;

        const bool collapsed = (curSatRatio > 0.5 && newSat < 0.99 * curSatRatio - 1e-4) ||
                               (curSatRatio <= 0.5 && newSat <= curSatRatio + 1e-4 && newErr >= maxRelErr - 1e-6);
        if (newStatus == FactorySolver::SolverResultStatus::SUCCESS && !collapsed) {
            curStatus = newStatus;
            maxRelErr = newErr;
            curSatRatio = newSat;
            solverOutOfSyncAfterRollback = false;
            ++result.stats.wysiwyg_pins_added;
            return true;
        }
        // Rollback conflicting pin in O(V+E) without paying a redundant FactorySolver solve
        if (!prevExpr.empty()) {
            previewGraph->setNodeMachineConstraintExpr(nodeId, prevExpr, prevMode);
        } else {
            previewGraph->setNodeMachineConstraint(nodeId, prevVal, prevMode);
        }
        restorePreviewSnapshot(snap);
        solverOutOfSyncAfterRollback = true;
        return false;
    };

    // Per-state failed-rollback tracking: reset whenever any pin succeeds so previously
    // rolled-back candidates can retry once another pin resolves coupled degrees of freedom.
    std::vector<uint8_t> srcFailedSincePin(activeSources.size(), 0);
    std::vector<uint8_t> nodeOverFailedSincePin(activeNodes.size(), 0);
    std::vector<uint8_t> nodeUnderFailedSincePin(activeNodes.size(), 0);
    auto resetFailedRetries = [&]() {
        std::fill(srcFailedSincePin.begin(), srcFailedSincePin.end(), 0);
        std::fill(nodeOverFailedSincePin.begin(), nodeOverFailedSincePin.end(), 0);
        std::fill(nodeUnderFailedSincePin.begin(), nodeUnderFailedSincePin.end(), 0);
    };

    constexpr double kLimitPinHeadroom = 1.0 + 1e-5;
    constexpr size_t kMaxRollbackTrialsPerPriority = 8;
    constexpr size_t kMaxBatchPins = 8;
    const bool enableBatchPins = (activeNodes.size() >= 32);

    auto tryBatchPortPins = [&](const std::vector<std::tuple<uint64_t, double, ConstraintMode>>& batch) -> bool {
        if (batch.size() < 2) return false;
        struct PrevPortState {
            uint64_t port_id = 0;
            double val = 0.0;
            ConstraintMode mode = ConstraintMode::LIMIT;
            std::string expr;
            gamedata::RateUnit unit = gamedata::RateUnit::PerSecond;
        };
        std::vector<PrevPortState> prevs;
        prevs.reserve(batch.size());
        const PreviewSolvedSnapshot snap = capturePreviewSnapshot();
        for (const auto& [portId, val, mode] : batch) {
            const Port* p = previewGraph->getPort(portId);
            if (!p) continue;
            prevs.push_back(PrevPortState{
                portId, p->user_constraint, p->constraint_mode, p->constraint_expr, p->constraint_expr_unit
            });
            previewGraph->setPortConstraint(portId, val, mode);
        }
        if (prevs.size() < 2) {
            for (const auto& st : prevs) {
                if (!st.expr.empty()) previewGraph->setPortConstraintExpr(st.port_id, st.expr, st.unit, st.mode);
                else previewGraph->setPortConstraint(st.port_id, st.val, st.mode);
            }
            return false;
        }
        const auto [newStatus, newErr, newSat] = evaluatePreviewError();
        ++result.stats.wysiwyg_pin_iterations;

        const bool collapsed = (curSatRatio > 0.5 && newSat < 0.99 * curSatRatio - 1e-4) ||
                               (curSatRatio <= 0.5 && newSat <= curSatRatio + 1e-4 && newErr >= maxRelErr - 1e-6);
        if (newStatus == FactorySolver::SolverResultStatus::SUCCESS && !collapsed) {
            curStatus = newStatus;
            maxRelErr = newErr;
            curSatRatio = newSat;
            solverOutOfSyncAfterRollback = false;
            result.stats.wysiwyg_pins_added += prevs.size();
            return true;
        }
        for (const auto& st : prevs) {
            if (!st.expr.empty()) previewGraph->setPortConstraintExpr(st.port_id, st.expr, st.unit, st.mode);
            else previewGraph->setPortConstraint(st.port_id, st.val, st.mode);
        }
        restorePreviewSnapshot(snap);
        solverOutOfSyncAfterRollback = true;
        return false;
    };

    auto tryBatchNodePins = [&](const std::vector<std::tuple<uint64_t, double, ConstraintMode>>& batch) -> bool {
        if (batch.size() < 2) return false;
        struct PrevNodeState {
            uint64_t node_id = 0;
            double val = 0.0;
            ConstraintMode mode = ConstraintMode::LIMIT;
            std::string expr;
        };
        std::vector<PrevNodeState> prevs;
        prevs.reserve(batch.size());
        const PreviewSolvedSnapshot snap = capturePreviewSnapshot();
        for (const auto& [nodeId, val, mode] : batch) {
            const Node* n = previewGraph->getNode(nodeId);
            if (!n) continue;
            prevs.push_back(PrevNodeState{
                nodeId, n->machine_constraint, n->machine_constraint_mode, n->machine_constraint_expr
            });
            previewGraph->setNodeMachineConstraint(nodeId, val, mode);
        }
        if (prevs.size() < 2) {
            for (const auto& st : prevs) {
                if (!st.expr.empty()) previewGraph->setNodeMachineConstraintExpr(st.node_id, st.expr, st.mode);
                else previewGraph->setNodeMachineConstraint(st.node_id, st.val, st.mode);
            }
            return false;
        }
        const auto [newStatus, newErr, newSat] = evaluatePreviewError();
        ++result.stats.wysiwyg_pin_iterations;

        const bool collapsed = (curSatRatio > 0.5 && newSat < 0.99 * curSatRatio - 1e-4) ||
                               (curSatRatio <= 0.5 && newSat <= curSatRatio + 1e-4 && newErr >= maxRelErr - 1e-6);
        if (newStatus == FactorySolver::SolverResultStatus::SUCCESS && !collapsed) {
            curStatus = newStatus;
            maxRelErr = newErr;
            curSatRatio = newSat;
            solverOutOfSyncAfterRollback = false;
            result.stats.wysiwyg_pins_added += prevs.size();
            return true;
        }
        for (const auto& st : prevs) {
            if (!st.expr.empty()) previewGraph->setNodeMachineConstraintExpr(st.node_id, st.expr, st.mode);
            else previewGraph->setNodeMachineConstraint(st.node_id, st.val, st.mode);
        }
        restorePreviewSnapshot(snap);
        solverOutOfSyncAfterRollback = true;
        return false;
    };

    const size_t maxWysiwygPins = std::clamp<size_t>(
        activeNodes.size() / 2 + kMaxWysiwygIterations, kMaxWysiwygIterations, 160);
    const absl::Time tPinLoopStart = absl::Now();

    // Never spin adding pins onto an already-infeasible preview graph (tightening constraints
    // can never restore feasibility). Scale pin budget with graph size while keeping a bounded
    // wall-clock guard so large 250+ node cyclic chains converge cleanly.
    for (size_t iter = 0;
         !verified && curStatus == FactorySolver::SolverResultStatus::SUCCESS && iter < maxWysiwygPins;
         ++iter) {
        if (iter >= kMaxWysiwygIterations &&
            absl::ToDoubleMilliseconds(absl::Now() - tPinLoopStart) > 6000.0) {
            break;
        }
        if (isCancelled(cancelFlag)) {
            result.status = GeneratorStatus::Cancelled;
            finalizeTiming();
            return result;
        }

        // Apply minimal pin(s) to resolve parallel-branch degrees of freedom
        bool appliedPin = false;

        // Priority 1: Under-utilized ResourceSource -> pin TARGET at lp_rate (avoids PUSH's
        // downstream no_overflow_ports lock, which conflicts with unavoidable byproducts).
        // Also allows upgrading an earlier LIMIT pin to TARGET if later pins shifted flow downward.
        if (enableBatchPins) {
            std::vector<size_t> p1BatchIdx;
            std::vector<std::tuple<uint64_t, double, ConstraintMode>> p1Batch;
            for (size_t si = 0; si < activeSources.size() && p1Batch.size() < kMaxBatchPins; ++si) {
                const auto& as = activeSources[si];
                if (as.pinned_target || srcFailedSincePin[si]) continue;
                const Port* p = previewGraph->getPort(as.port_id);
                const double solvedR = p ? p->rate : 0.0;
                if (as.lp_rate - solvedR > kWysiwygRelTol * std::max(1.0, as.lp_rate)) {
                    p1BatchIdx.push_back(si);
                    p1Batch.emplace_back(as.port_id, as.lp_rate, ConstraintMode::TARGET);
                }
            }
            if (p1Batch.size() >= 2 && tryBatchPortPins(p1Batch)) {
                for (size_t si : p1BatchIdx) activeSources[si].pinned_target = true;
                resetFailedRetries();
                appliedPin = true;
            }
        }
        if (!appliedPin) {
            for (size_t si = 0; si < activeSources.size(); ++si) {
                auto& as = activeSources[si];
                if (as.pinned_target || srcFailedSincePin[si]) continue;
                const Port* p = previewGraph->getPort(as.port_id);
                const double solvedR = p ? p->rate : 0.0;
                if (as.lp_rate - solvedR > kWysiwygRelTol * std::max(1.0, as.lp_rate)) {
                    if (tryPortPin(as.port_id, as.lp_rate, ConstraintMode::TARGET) ||
                        tryPortPin(as.port_id, as.lp_rate, ConstraintMode::PUSH)) {
                        as.pinned_target = true;
                        resetFailedRetries();
                        appliedPin = true;
                        break;
                    }
                    srcFailedSincePin[si] = 1;
                }
            }
        }
        if (appliedPin) {
            if (curStatus == FactorySolver::SolverResultStatus::SUCCESS && maxRelErr <= kWysiwygRelTol) {
                verified = true;
                break;
            }
            continue;
        }

        // Priority 2: Over-utilized ResourceSource -> cap with LIMIT at lp_rate (+tiny FP headroom)
        if (enableBatchPins) {
            std::vector<size_t> p2BatchIdx;
            std::vector<std::tuple<uint64_t, double, ConstraintMode>> p2Batch;
            for (size_t si = 0; si < activeSources.size() && p2Batch.size() < kMaxBatchPins; ++si) {
                const auto& as = activeSources[si];
                if (as.pinned_limit || as.pinned_target || srcFailedSincePin[si]) continue;
                const Port* p = previewGraph->getPort(as.port_id);
                const double solvedR = p ? p->rate : 0.0;
                if (solvedR - as.lp_rate > kWysiwygRelTol * std::max(1.0, as.lp_rate)) {
                    p2BatchIdx.push_back(si);
                    p2Batch.emplace_back(as.port_id, as.lp_rate * kLimitPinHeadroom, ConstraintMode::LIMIT);
                }
            }
            if (p2Batch.size() >= 2 && tryBatchPortPins(p2Batch)) {
                for (size_t si : p2BatchIdx) activeSources[si].pinned_limit = true;
                resetFailedRetries();
                appliedPin = true;
            }
        }
        if (!appliedPin) {
            for (size_t si = 0; si < activeSources.size(); ++si) {
                auto& as = activeSources[si];
                if (as.pinned_limit || as.pinned_target || srcFailedSincePin[si]) continue;
                const Port* p = previewGraph->getPort(as.port_id);
                const double solvedR = p ? p->rate : 0.0;
                if (solvedR - as.lp_rate > kWysiwygRelTol * std::max(1.0, as.lp_rate)) {
                    if (tryPortPin(as.port_id, as.lp_rate * kLimitPinHeadroom, ConstraintMode::LIMIT)) {
                        as.pinned_limit = true;
                        resetFailedRetries();
                        appliedPin = true;
                        break;
                    }
                    srcFailedSincePin[si] = 1;
                }
            }
        }
        if (appliedPin) {
            if (curStatus == FactorySolver::SolverResultStatus::SUCCESS && maxRelErr <= kWysiwygRelTol) {
                verified = true;
                break;
            }
            continue;
        }

        // Priority 3: Over-utilized recipe nodes -> cap with LIMIT machine constraint (try top-K descending)
        std::vector<std::pair<double, size_t>> overCands;
        for (size_t i = 0; i < activeNodes.size(); ++i) {
            if (activeNodes[i].pinned_limit || activeNodes[i].pinned_target || nodeOverFailedSincePin[i]) continue;
            const Node* n = previewGraph->getNode(activeNodes[i].node_id);
            const double solvedM = n ? n->machine_count : 0.0;
            const double overRel = (solvedM - activeNodes[i].lp_machines) / std::max(1.0, activeNodes[i].lp_machines);
            if (overRel > kWysiwygRelTol) {
                overCands.emplace_back(overRel, i);
            }
        }
        std::sort(overCands.begin(), overCands.end(), [](const auto& a, const auto& b) {
            return a.first > b.first;
        });
        if (enableBatchPins && overCands.size() >= 2) {
            std::unordered_set<uint32_t> batchRes;
            std::vector<size_t> p3BatchIdx;
            std::vector<std::tuple<uint64_t, double, ConstraintMode>> p3Batch;
            for (const auto& [_, idx] : overCands) {
                if (p3Batch.size() >= kMaxBatchPins) break;
                const auto& cand = candidates[activeNodes[idx].cand_idx];
                bool disjoint = true;
                for (const auto& [r, _a] : cand.in_amounts) {
                    if (batchRes.count(r) > 0) { disjoint = false; break; }
                }
                if (disjoint) {
                    for (const auto& [r, _a] : cand.out_amounts) {
                        if (batchRes.count(r) > 0) { disjoint = false; break; }
                    }
                }
                if (!disjoint) continue;
                for (const auto& [r, _a] : cand.in_amounts) batchRes.insert(r);
                for (const auto& [r, _a] : cand.out_amounts) batchRes.insert(r);
                p3BatchIdx.push_back(idx);
                p3Batch.emplace_back(
                    activeNodes[idx].node_id,
                    activeNodes[idx].lp_machines * kLimitPinHeadroom,
                    ConstraintMode::LIMIT);
            }
            if (p3Batch.size() >= 2 && tryBatchNodePins(p3Batch)) {
                for (size_t idx : p3BatchIdx) activeNodes[idx].pinned_limit = true;
                resetFailedRetries();
                appliedPin = true;
            }
        }
        if (!appliedPin) {
            for (size_t ti = 0; ti < overCands.size() && ti < kMaxRollbackTrialsPerPriority; ++ti) {
                const size_t idx = overCands[ti].second;
                if (tryNodePin(activeNodes[idx].node_id,
                               activeNodes[idx].lp_machines * kLimitPinHeadroom,
                               ConstraintMode::LIMIT)) {
                    activeNodes[idx].pinned_limit = true;
                    resetFailedRetries();
                    appliedPin = true;
                    break;
                }
                nodeOverFailedSincePin[idx] = 1;
            }
        }
        if (appliedPin) {
            if (curStatus == FactorySolver::SolverResultStatus::SUCCESS && maxRelErr <= kWysiwygRelTol) {
                verified = true;
                break;
            }
            continue;
        }

        // Priority 4: Under-utilized recipe nodes -> pin TARGET machine constraint (try top-K descending).
        // Allows upgrading an earlier LIMIT pin to TARGET if later pins shifted balance downward.
        std::vector<std::pair<double, size_t>> underCands;
        for (size_t i = 0; i < activeNodes.size(); ++i) {
            if (activeNodes[i].pinned_target || nodeUnderFailedSincePin[i]) continue;
            const Node* n = previewGraph->getNode(activeNodes[i].node_id);
            const double solvedM = n ? n->machine_count : 0.0;
            const double underRel = (activeNodes[i].lp_machines - solvedM) / std::max(1.0, activeNodes[i].lp_machines);
            if (underRel > kWysiwygRelTol) {
                underCands.emplace_back(underRel, i);
            }
        }
        std::sort(underCands.begin(), underCands.end(), [](const auto& a, const auto& b) {
            return a.first > b.first;
        });
        if (enableBatchPins && underCands.size() >= 2) {
            std::unordered_set<uint32_t> batchRes;
            std::vector<size_t> p4BatchIdx;
            std::vector<std::tuple<uint64_t, double, ConstraintMode>> p4Batch;
            for (const auto& [_, idx] : underCands) {
                if (p4Batch.size() >= kMaxBatchPins) break;
                const auto& cand = candidates[activeNodes[idx].cand_idx];
                bool disjoint = true;
                for (const auto& [r, _a] : cand.in_amounts) {
                    if (batchRes.count(r) > 0) { disjoint = false; break; }
                }
                if (disjoint) {
                    for (const auto& [r, _a] : cand.out_amounts) {
                        if (batchRes.count(r) > 0) { disjoint = false; break; }
                    }
                }
                if (!disjoint) continue;
                for (const auto& [r, _a] : cand.in_amounts) batchRes.insert(r);
                for (const auto& [r, _a] : cand.out_amounts) batchRes.insert(r);
                p4BatchIdx.push_back(idx);
                p4Batch.emplace_back(
                    activeNodes[idx].node_id,
                    activeNodes[idx].lp_machines,
                    ConstraintMode::TARGET);
            }
            if (p4Batch.size() >= 2 && tryBatchNodePins(p4Batch)) {
                for (size_t idx : p4BatchIdx) activeNodes[idx].pinned_target = true;
                resetFailedRetries();
                appliedPin = true;
            }
        }
        if (!appliedPin) {
            for (size_t ti = 0; ti < underCands.size() && ti < kMaxRollbackTrialsPerPriority; ++ti) {
                const size_t idx = underCands[ti].second;
                if (tryNodePin(activeNodes[idx].node_id, activeNodes[idx].lp_machines, ConstraintMode::TARGET)) {
                    activeNodes[idx].pinned_target = true;
                    resetFailedRetries();
                    appliedPin = true;
                    break;
                }
                nodeUnderFailedSincePin[idx] = 1;
            }
        }
        if (appliedPin) {
            if (curStatus == FactorySolver::SolverResultStatus::SUCCESS && maxRelErr <= kWysiwygRelTol) {
                verified = true;
                break;
            }
            continue;
        }

        if (!appliedPin) {
            break;
        }
    }

    if (solverOutOfSyncAfterRollback) {
        const auto [syncStatus, syncErr, syncSat] = evaluatePreviewError();
        (void)syncSat;
        curStatus = syncStatus;
        maxRelErr = syncErr;
        verified = (curStatus == FactorySolver::SolverResultStatus::SUCCESS && maxRelErr <= kWysiwygRelTol);
    }

    // Post-WYSIWYG zero-machine ghost cleanup: if FactorySolver solved any recipe node to
    // identically zero flow (<= 1e-9 machines and crafts) AND none of its outgoing wires feed
    // an active downstream node (preventing any unwired-input creation), remove those truly
    // dead ghost nodes cleanly.
    if (verified) {
        std::unordered_set<uint64_t> activeNodeIdSet;
        for (const auto& an : activeNodes) {
            const Node* n = previewGraph->getNode(an.node_id);
            if (n && (n->machine_count > kZeroEps || n->crafts > kZeroEps)) {
                activeNodeIdSet.insert(an.node_id);
            }
        }
        std::unordered_set<uint64_t> feedsActiveNode;
        for (const Connection& c : previewGraph->getConnections()) {
            const Port* fp = previewGraph->getPort(c.from_port);
            const Port* tp = previewGraph->getPort(c.to_port);
            if (fp && tp && activeNodeIdSet.count(tp->node_id) > 0) {
                feedsActiveNode.insert(fp->node_id);
            }
        }
        std::vector<uint64_t> deadNodeIds;
        for (const auto& an : activeNodes) {
            const Node* n = previewGraph->getNode(an.node_id);
            if (n && n->machine_count <= kZeroEps && n->crafts <= kZeroEps &&
                feedsActiveNode.count(an.node_id) == 0) {
                deadNodeIds.push_back(an.node_id);
            }
        }
        if (!deadNodeIds.empty()) {
            std::unordered_set<uint64_t> deadSet(deadNodeIds.begin(), deadNodeIds.end());
            for (uint64_t nid : deadNodeIds) {
                previewGraph->removeNode(nid);
            }
            activeNodes.erase(
                std::remove_if(activeNodes.begin(), activeNodes.end(),
                               [&](const ActiveNodeInfo& an) { return deadSet.count(an.node_id) > 0; }),
                activeNodes.end());
            // Remove any now-unconnected ResourceSource terminals
            std::unordered_set<uint64_t> deadSrcSet;
            for (const auto& as : activeSources) {
                bool hasConn = false;
                for (const Connection& c : previewGraph->getConnections()) {
                    if (c.from_port == as.port_id) {
                        hasConn = true;
                        break;
                    }
                }
                if (!hasConn) {
                    previewGraph->removeNode(as.node_id);
                    deadSrcSet.insert(as.node_id);
                }
            }
            if (!deadSrcSet.empty()) {
                activeSources.erase(
                    std::remove_if(activeSources.begin(), activeSources.end(),
                                   [&](const ActiveSourceInfo& as) { return deadSrcSet.count(as.node_id) > 0; }),
                    activeSources.end());
            }
            const auto [postStatus, postErr, postSat] = evaluatePreviewError();
            (void)postSat;
            curStatus = postStatus;
            maxRelErr = postErr;
            verified = (curStatus == FactorySolver::SolverResultStatus::SUCCESS && maxRelErr <= kWysiwygRelTol);
        }
    }

    result.wysiwyg_verified = verified;
    result.wysiwyg_max_rel_error = maxRelErr;
    result.stats.synthesize_time_ms = absl::ToDoubleMilliseconds(absl::Now() - tSynthStart);

    // 4.6 Auto-Layout Pass (anchored at (0, 0))
    const absl::Time tLayoutStart = absl::Now();
    AutoLayoutOptions layoutOpts = req.layout_options;
    layoutOpts.preserve_centroid = false;

    const AutoLayoutResult layoutRes =
        computeGraphAutoLayout(*previewGraph, previewSolver.get(), layoutOpts);

    for (const auto& [key, pos] : layoutRes.item_positions) {
        if (key.kind == LayoutItemKind::RealNode) {
            previewGraph->setNodePosition(key.id, pos);
        }
    }
    for (const auto& [ekey, wps] : layoutRes.edge_waypoints) {
        if (!ekey.is_crossing) {
            previewGraph->setConnectionWaypoints(ekey.connection_id, wps);
            previewGraph->setConnectionLabelWaypoint(ekey.connection_id, std::nullopt);
        }
    }
    result.preview_bounding_box = layoutRes.bounding_box;
    result.stats.layout_time_ms = absl::ToDoubleMilliseconds(absl::Now() - tLayoutStart);

    // 4.7 Populate Summary Vectors
    result.active_recipes.reserve(activeNodes.size());
    double totalMachines = 0.0;
    double totalBuiltMachines = 0.0;
    for (const auto& an : activeNodes) {
        const auto& cand = candidates[an.cand_idx];
        const Node* n = previewGraph->getNode(an.node_id);
        const double solvedM = n ? n->machine_count : an.lp_machines;
        const double solvedC = n ? n->crafts : an.lp_crafts;
        totalMachines += solvedM;
        if (solvedM > kZeroEps) {
            totalBuiltMachines += std::max(1.0, std::ceil(std::max(0.0, solvedM - 1e-6)));
        }
        result.active_recipes.push_back(GeneratorActiveRecipeSummary{
            cand.recipe_idx,
            pkg->recipes[cand.recipe_idx].id,
            cand.machine_id,
            solvedC,
            solvedM,
            an.node_id
        });
    }
    result.total_machines = totalMachines;
    result.total_built_machines = totalBuiltMachines;
    result.stats.active_recipes = result.active_recipes.size();

    // Used external inputs + extractor outputs
    std::map<uint32_t, double> usedInputsMap;
    for (const auto& as : activeSources) {
        usedInputsMap[as.res_idx] += as.lp_rate;
    }
    if (req.include_extractor_nodes) {
        for (const auto& an : activeNodes) {
            const auto& cand = candidates[an.cand_idx];
            if (!cand.is_extractor && !index.isExtractorRecipe(cand.recipe_idx)) continue;
            for (const auto& [resIdx, amt] : cand.out_amounts) {
                if (isTargetRes[resIdx]) continue;
                usedInputsMap[resIdx] += amt * an.lp_crafts;
            }
        }
    }
    for (const auto& [resIdx, rate] : usedInputsMap) {
        if (rate <= kZeroEps) continue;
        result.used_inputs.push_back(GeneratorResourceRate{
            pkg->resources[resIdx].id, rate, index.isNaturalRaw(resIdx)
        });
    }

    for (const auto& t : targets) {
        const bool isCoProd = (t.mode == GeneratorTargetMode::CoProduct);
        double prodRate = t.rate_per_s;
        if (isCoProd) {
            const int32_t slot = resToConeSlot[t.res_idx];
            prodRate = (slot >= 0) ? sSol[static_cast<size_t>(slot)] : 0.0;
        }
        result.produced_targets.push_back(GeneratorResourceRate{
            t.res_id, prodRate, index.isNaturalRaw(t.res_idx), isCoProd
        });
    }

    for (size_t c = 0; c < numConeRes; ++c) {
        if (sSol[c] <= kZeroEps) continue;
        const uint32_t resIdx = coneResources[c];
        if (isCoProductTargetRes[resIdx]) continue;
        result.excess_byproducts.push_back(GeneratorResourceRate{
            pkg->resources[resIdx].id, sSol[c], index.isNaturalRaw(resIdx), false
        });
    }

    if (previewSolver) {
        result.total_metrics = previewSolver->getTotals();
    }

    result.preview_graph = std::move(previewGraph);
    result.preview_solver = std::move(previewSolver);
    result.status = GeneratorStatus::Success;
    finalizeTiming();
    return result;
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
                if (!inp.unlimited && inp.canonical_limit_per_s <= kZeroEps) {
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
            if (!inp.unlimited && inp.canonical_limit_per_s <= kZeroEps) {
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

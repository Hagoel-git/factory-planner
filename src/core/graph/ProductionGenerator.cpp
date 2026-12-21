#include "core/graph/ProductionGenerator.h"

#include <absl/log/log.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include <algorithm>
#include <cctype>
#include <cmath>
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
constexpr double kReadyIntermediateWeightScale = 1e-4;
constexpr double kNonExtractableRawPenalty = 500.0;
constexpr double kDisposalSinkBypWeight = 0.1;
constexpr size_t kMaxRecyclingRecipes = 2000;
constexpr size_t kMaxRecyclingRecipesLarge = 200;
constexpr size_t kUnconstrainedConeThreshold = 2500;
constexpr size_t kLargeConeAlternateBudget = 1200;
constexpr size_t kLargeConeSpineFanout = 4;
constexpr size_t kLargeConePerResFanout = 16;
constexpr size_t kMaxWysiwygIterations = 32;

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

MPSolver::ResultStatus solveGlopWithRetry(MPSolver& solver) {
    auto isTerminalStatus = [](MPSolver::ResultStatus st) {
        return st == MPSolver::OPTIMAL ||
               st == MPSolver::INFEASIBLE ||
               st == MPSolver::UNBOUNDED;
    };

    MPSolver::ResultStatus status = solver.Solve();
    if (isTerminalStatus(status)) {
        return status;
    }
    if (status == MPSolver::ABNORMAL) {
        MPSolverParameters params;
        params.SetIntegerParam(MPSolverParameters::INCREMENTALITY, MPSolverParameters::INCREMENTALITY_OFF);
        status = solver.Solve(params);
        if (isTerminalStatus(status)) {
            return status;
        }
        params.SetIntegerParam(MPSolverParameters::PRESOLVE, MPSolverParameters::PRESOLVE_OFF);
        status = solver.Solve(params);
        if (isTerminalStatus(status)) {
            return status;
        }
        params.SetIntegerParam(MPSolverParameters::LP_ALGORITHM, MPSolverParameters::PRIMAL);
        status = solver.Solve(params);
        if (isTerminalStatus(status)) {
            return status;
        }
        MPSolverParameters noScaleParams;
        noScaleParams.SetIntegerParam(MPSolverParameters::INCREMENTALITY, MPSolverParameters::INCREMENTALITY_OFF);
        noScaleParams.SetIntegerParam(MPSolverParameters::PRESOLVE, MPSolverParameters::PRESOLVE_OFF);
        noScaleParams.SetIntegerParam(MPSolverParameters::SCALING, MPSolverParameters::SCALING_OFF);
        status = solver.Solve(noScaleParams);
    }
    return status;
}

struct StageLockHandle {
    MPConstraint* constraint = nullptr;
    double objective_val = 0.0;
    double max_abs_coeff = 1.0;

    void relax(double relTol, double absTol) const {
        if (constraint != nullptr && max_abs_coeff > 0.0) {
            const double scaledObj = objective_val / max_abs_coeff;
            const double scaledTol = std::max(absTol, relTol * std::abs(scaledObj));
            constraint->SetUB(scaledObj + scaledTol);
        }
    }
};

using LpTerms = std::vector<std::pair<MPVariable*, double>>;

MPSolver::ResultStatus solveMinimizeStage(
    MPSolver& solver,
    const LpTerms& terms,
    double& outObjectiveVal) {
    operations_research::MPObjective* obj = solver.MutableObjective();
    obj->Clear();
    double maxAbsCoeff = 0.0;
    for (const auto& [var, coeff] : terms) {
        if (var != nullptr && std::isfinite(coeff) && coeff != 0.0) {
            maxAbsCoeff = std::max(maxAbsCoeff, std::abs(coeff));
        }
    }
    const double invScale = (maxAbsCoeff > 0.0) ? (1.0 / maxAbsCoeff) : 1.0;
    for (const auto& [var, coeff] : terms) {
        if (var != nullptr && std::isfinite(coeff) && coeff != 0.0) {
            obj->SetCoefficient(var, obj->GetCoefficient(var) + coeff * invScale);
        }
    }
    obj->SetOptimizationDirection(false);
    const MPSolver::ResultStatus status = solveGlopWithRetry(solver);
    if (status == MPSolver::OPTIMAL) {
        outObjectiveVal = (maxAbsCoeff > 0.0) ? (obj->Value() * maxAbsCoeff) : obj->Value();
    }
    return status;
}

void fixZeroVariablesByReducedCost(
    const std::vector<MPVariable*>& xVars,
    const std::vector<MPVariable*>& uVars,
    const std::vector<MPVariable*>& sVars,
    double objScale) {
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
        return;
    }

    // Under minimization, a non-basic variable at lb=0 with strictly positive reduced cost
    // is provably zero in every optimal solution of this stage. Fixing it prevents downstream
    // tie-break stages from spending +tol lock slack on phantom ~1e-7 dust nodes.
    const double rcTol = std::max(1e-9 * std::max(1.0, objScale), 1e-6 * maxAbsRc);
    std::vector<MPVariable*> varsToFix;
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

    for (MPVariable* v : varsToFix) {
        v->SetUB(0.0);
    }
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
        if (var == nullptr || coeff == 0.0) continue;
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
            if (var != nullptr && coeff > 0.0 && var->lb() <= 0.0) {
                var->SetUB(0.0);
            }
        }
        return handle;
    }

    const double scaledObj = objectiveVal / maxAbsCoeff;
    const double scaledTol = std::max(1e-11, 1e-8 * std::abs(scaledObj));
    MPConstraint* c = solver.MakeRowConstraint(
        -MPSolver::infinity(),
        scaledObj + scaledTol);
    for (const auto& [var, coeff] : terms) {
        if (var != nullptr && coeff != 0.0) {
            c->SetCoefficient(var, c->GetCoefficient(var) + coeff / maxAbsCoeff);
        }
    }
    handle.constraint = c;
    handle.objective_val = objectiveVal;
    handle.max_abs_coeff = maxAbsCoeff;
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
};

bool stoichiometriesEqual(
    const std::map<uint32_t, double>& a,
    const std::map<uint32_t, double>& b) {
    if (a.size() != b.size()) return false;
    auto itA = a.begin();
    auto itB = b.begin();
    while (itA != a.end()) {
        if (itA->first != itB->first) return false;
        if (std::abs(itA->second - itB->second) > 1e-9 * std::max(1.0, std::abs(itA->second))) {
            return false;
        }
        ++itA;
        ++itB;
    }
    return true;
}

bool candidateDominates(
    const EvaluatedCandidate& a,
    const EvaluatedCandidate& b,
    const std::vector<LinearMetricInfo>& linearMetrics) {
    if (a.recipe_idx != b.recipe_idx) return false;
    if (!stoichiometriesEqual(a.in_amounts, b.in_amounts)) return false;
    if (!stoichiometriesEqual(a.out_amounts, b.out_amounts)) return false;
    if (a.craft_time_s > b.craft_time_s + 1e-12) return false;
    if (!a.is_preferred_machine && b.is_preferred_machine) return false;

    bool strictlyBetter = (a.craft_time_s < b.craft_time_s - 1e-12) ||
                          (a.is_preferred_machine && !b.is_preferred_machine);

    for (const auto& lm : linearMetrics) {
        auto itA = a.metric_per_craft.find(lm.metric_id);
        auto itB = b.metric_per_craft.find(lm.metric_id);
        const double valA = (itA != a.metric_per_craft.end()) ? std::max(0.0, itA->second) : 0.0;
        const double valB = (itB != b.metric_per_craft.end()) ? std::max(0.0, itB->second) : 0.0;
        if (valA > valB + 1e-12) {
            return false;
        }
        if (valA < valB - 1e-12) {
            strictlyBetter = true;
        }
    }

    // Identical stoichiometry, speed, metrics, and preference: deterministic tie-break by machine_idx
    if (!strictlyBetter) {
        return a.machine_idx < b.machine_idx;
    }
    return true;
}

} // namespace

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

    idx.m_isExtractorRecipe.assign(numRec, 0);
    idx.m_isDisposalRecipe.assign(numRec, 0);
    idx.m_recipeStaticInputs.resize(numRec);
    idx.m_recipeMandatoryInputs.resize(numRec);
    idx.m_recipeStaticOutputs.resize(numRec);
    idx.m_recipeNetSelfLoopResources.resize(numRec);
    idx.m_recipeParamInputGroups.resize(numRec);
    idx.m_recipeExtraPorts.resize(numRec);
    idx.m_recipeHasAnyExtraInput.assign(numRec, 0);
    idx.m_recipeHasAnyExtraOutput.assign(numRec, 0);

    // Track per-resource kind index for median port amount computation
    std::unordered_map<std::string, size_t> kindIdToIdx;
    kindIdToIdx.reserve(pkg.resource_kinds.size() + 2);
    std::vector<std::string> kindIds;
    kindIds.reserve(pkg.resource_kinds.size() + 2);
    for (const auto& kd : pkg.resource_kinds) {
        kindIdToIdx[kd.id] = kindIds.size();
        kindIds.push_back(kd.id);
    }
    std::vector<size_t> resKindIdx(numRes, 0);
    for (size_t i = 0; i < numRes; ++i) {
        const std::string& kid = pkg.resources[i].kind;
        auto it = kindIdToIdx.find(kid);
        if (it == kindIdToIdx.end()) {
            size_t newIdx = kindIds.size();
            kindIdToIdx[kid] = newIdx;
            kindIds.push_back(kid);
            resKindIdx[i] = newIdx;
        } else {
            resKindIdx[i] = it->second;
        }
    }
    std::vector<std::vector<double>> kindAmounts(kindIds.size());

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
        if ((r & 4095u) == 0 && isCancelled(cancelFlag)) {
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

        for (const auto& p : rec.in) {
            if (p.res.has_value()) {
                auto it = idx.m_resourceIdToIdx.find(*p.res);
                if (it == idx.m_resourceIdToIdx.end()) continue;
                const uint32_t resIdx = it->second;
                recIn.push_back(resIdx);
                idx.m_consumersOf[resIdx].push_back(rIdx);

                const double expectedAmt = p.amount * p.chance;
                if (p.amount > 0.0 && std::isfinite(p.amount)) {
                    kindAmounts[resKindIdx[resIdx]].push_back(p.amount);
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
            if (p.res.has_value()) {
                auto it = idx.m_resourceIdToIdx.find(*p.res);
                if (it == idx.m_resourceIdToIdx.end()) continue;
                const uint32_t resIdx = it->second;
                recOut.push_back(resIdx);

                const double expectedAmt = p.amount * p.chance;
                if (p.amount > 0.0 && std::isfinite(p.amount)) {
                    kindAmounts[resKindIdx[resIdx]].push_back(p.amount);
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
                        idx.m_producersOf[resIdx].push_back(rIdx);
                    }
                }
            }
        }

        // Only index as a producer of `resIdx` if the recipe is NOT a net-non-positive unconditional
        // self-loop on `resIdx` (e.g. Uranium Cell consuming 8 Sulfuric Acid and returning 2).
        for (const auto& [resIdx, outAmt] : staticOutAmt) {
            const double uncondIn = findPortAmt(uncondStaticInAmt, resIdx);
            if (uncondIn <= kZeroEps || outAmt > uncondIn + kZeroEps) {
                idx.m_producersOf[resIdx].push_back(rIdx);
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
                }
                // Self-sustained loop resource does not block steady-state operation
                recMandIn.erase(std::remove(recMandIn.begin(), recMandIn.end(), resIdx), recMandIn.end());
            }
        }

        sortUnique(recIn);
        sortUnique(recMandIn);
        sortUnique(recOut);
        sortUnique(idx.m_recipeNetSelfLoopResources[rIdx]);
    }

    // 5. Profile extra_ports batch evaluation (only for machines with extra_ports)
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
                        idx.m_recipeExtraPorts[rIdx].push_back(ExtraPortIncidence{resIdx, mIdx, ep.is_input});
                        if (ep.is_input) {
                            idx.m_consumersOf[resIdx].push_back(rIdx);
                            idx.m_recipeHasAnyExtraInput[rIdx] = 1;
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
                            idx.m_recipeExtraPorts[rIdx].push_back(ExtraPortIncidence{resIdx, mIdx, isInput});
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

    // 6. Classify extractor recipes (in = []) & disposal sink recipes (out = [])
    for (size_t r = 0; r < numRec; ++r) {
        const uint32_t rIdx = static_cast<uint32_t>(r);
        const bool hasStaticIn = !idx.m_recipeStaticInputs[rIdx].empty();
        const bool hasAnyIn = hasStaticIn || (idx.m_recipeHasAnyExtraInput[rIdx] != 0);
        const bool hasAnyOut = !idx.m_recipeStaticOutputs[rIdx].empty() ||
                               (idx.m_recipeHasAnyExtraOutput[rIdx] != 0);

        if (!hasStaticIn && hasAnyOut) {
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
    // Non-extractor producers are checked across all pack recipes (ignoring visibility) so hiding
    // an endgame recipe via Project Globals never promotes its output into a free raw resource.
    for (size_t i = 0; i < numRes; ++i) {
        const uint32_t resIdx = static_cast<uint32_t>(i);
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
        idx.m_resourceUnitScale[i] = kindMedians[resKindIdx[i]];
    }

    idx.m_buildTimeMs = absl::ToDoubleMilliseconds(absl::Now() - tStart);
    return idx;
}

bool CatalogIncidenceIndex::isNaturalRaw(std::string_view resId) const {
    auto it = m_resourceIdToIdx.find(std::string(resId));
    return (it != m_resourceIdToIdx.end()) && isNaturalRaw(it->second);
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
            case GeneratorObjectiveKind::MinimizeRawInputs:  return "raw";
            case GeneratorObjectiveKind::MinimizeMachines:   return "machines";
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
            << " cand=" << result.stats.evaluated_candidates
            << " large_cone=" << (result.stats.large_cone_mode ? 1 : 0)
            << " active=" << result.stats.active_recipes
            << " machines=" << result.total_machines
            << " (built=" << static_cast<int64_t>(std::llround(result.total_built_machines)) << ")"
            << " ms[idx=" << result.stats.index_time_ms
            << " prune=" << result.stats.prune_time_ms
            << " eval=" << result.stats.eval_time_ms
            << " lp=" << result.stats.lp_time_ms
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
    };

    std::unordered_map<uint32_t, size_t> targetSlotByRes;
    std::vector<ResolvedTarget> targets;
    std::vector<uint8_t> isTargetRes(numRes, 0);

    for (const auto& tspec : req.targets) {
        const std::string resolvedId = pkg->resolveResourceId(tspec.resource_id);
        auto it = index.m_resourceIdToIdx.find(resolvedId);
        if (it == index.m_resourceIdToIdx.end()) {
            result.status = GeneratorStatus::InvalidRequest;
            result.error_message = "Unknown target resource: '" + tspec.resource_id + "'.";
            finalizeTiming();
            return result;
        }
        double rate = tspec.canonical_rate_per_s;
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

        const uint32_t resIdx = it->second;
        auto slotIt = targetSlotByRes.find(resIdx);
        if (slotIt == targetSlotByRes.end()) {
            targetSlotByRes[resIdx] = targets.size();
            targets.push_back(ResolvedTarget{
                resIdx, resolvedId, rate, tspec.rate_expr, tspec.rate_unit, 1
            });
            isTargetRes[resIdx] = 1;
        } else {
            auto& existing = targets[slotIt->second];
            existing.rate_per_s += rate;
            existing.single_rate_expr.clear();
            ++existing.spec_count;
        }
    }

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

    // Effective available inputs I
    std::vector<uint8_t> availInput(numRes, 0);
    std::vector<uint8_t> inputUnlimited(numRes, 0);
    std::vector<uint8_t> disabledInput(numRes, 0);
    std::vector<double> inputCap(numRes, 0.0);
    std::vector<std::optional<double>> inputCustomWeight(numRes);
    std::vector<const GeneratorInputSpec*> userInputSpec(numRes, nullptr);

    if (req.auto_raw_inputs) {
        for (uint32_t resIdx : index.m_naturalRawResources) {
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

    auto isExtractorAllowedFor = [&](uint32_t rIdx, uint32_t resIdx) -> bool {
        if (!req.include_extractor_nodes) return false;
        if (!availInput[resIdx] || disabledInput[resIdx]) return false;
        return isRecipeAllowed(rIdx);
    };

    // Helper: resource unit normalization weight
    auto resourceNormWeight = [&](uint32_t resIdx) -> double {
        if (!req.weights.normalize_resource_kinds) {
            return 1.0;
        }
        return 1.0 / std::max(1.0, index.resourceUnitScale(resIdx));
    };

    // Helper: external input cost weight
    auto inputCostWeight = [&](uint32_t resIdx) -> double {
        if (inputCustomWeight[resIdx].has_value()) {
            return std::max(0.0, *inputCustomWeight[resIdx]);
        }
        const double wNorm = resourceNormWeight(resIdx);
        if (!index.isNaturalRaw(resIdx)) {
            return kReadyIntermediateWeightScale * wNorm;
        }
        if (index.packHasExtractors() && index.extractorsOf(resIdx).empty()) {
            return kNonExtractableRawPenalty * wNorm;
        }
        return wNorm;
    };

    // ------------------------------------------------------------------------
    // 1. Stage B — Bidirectional Pruning (Backward BFS -> Dead-End -> Byproduct)
    // ------------------------------------------------------------------------
    const absl::Time tPruneStart = absl::Now();

    auto hasExternalSupply = [&](uint32_t resIdx) -> bool {
        return availInput[resIdx] && (inputUnlimited[resIdx] || inputCap[resIdx] > kZeroEps);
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
        for (const auto& ep : index.m_recipeExtraPorts[rIdx]) {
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

        // GTNH Hub Stop Rule: unlimited natural raw resources stop backward expansion
        if (req.auto_raw_inputs && index.isNaturalRaw(resIdx) && isUnlimitedNoCustomWeight) {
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

        for (uint32_t rIdx : index.m_producersOf[resIdx]) {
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

    if (largeConeMode) {
        // Forward shortest-path distance from available inputs over dense CatalogIncidenceIndex tables
        constexpr uint32_t kInfDist = std::numeric_limits<uint32_t>::max();
        std::vector<uint32_t> resDist(numRes, kInfDist);
        std::vector<uint32_t> recUnmet(numRec, 0);
        std::vector<uint32_t> recMaxInDist(numRec, 0);
        std::vector<uint8_t> recReachable(numRec, 0);
        std::queue<uint32_t> fwdQ;

        for (size_t i = 0; i < numRes; ++i) {
            const uint32_t ri = static_cast<uint32_t>(i);
            if (hasExternalSupply(ri)) {
                resDist[ri] = 0;
                fwdQ.push(ri);
            }
        }

        // Track when all targets have been reached so forward BFS can stop right after
        // finishing layer maxTargetDist (no recipe with maxInDist > maxTargetDist can
        // enter Phase A or Phase B).
        size_t unreachedTargets = 0;
        uint32_t maxTargetDist = 0;
        for (const auto& t : targets) {
            if (resDist[t.res_idx] == kInfDist) {
                ++unreachedTargets;
            }
        }
        auto recordResourceDist = [&](uint32_t outR, uint32_t outD) {
            if (resDist[outR] > outD) {
                if (isTargetRes[outR] && resDist[outR] == kInfDist && unreachedTargets > 0) {
                    --unreachedTargets;
                    maxTargetDist = std::max(maxTargetDist, outD);
                }
                resDist[outR] = outD;
                fwdQ.push(outR);
            }
        };

        // Count unmet mandatory inputs per recipe (fixed mandatory inputs only for fast O(R+P) sweep;
        // optional/param-choice groups are checked lazily when recUnmet hits 0).
        for (size_t r = 0; r < numRec; ++r) {
            if ((r & 8191u) == 0 && isCancelled(cancelFlag)) {
                result.status = GeneratorStatus::Cancelled;
                finalizeTiming();
                return result;
            }
            const uint32_t rIdx = static_cast<uint32_t>(r);
            if (index.m_isExtractorRecipe[rIdx] || index.m_isDisposalRecipe[rIdx]) continue;
            if (!index.m_visibility.isRecipeVisible(rIdx) || blacklistedRecipes[rIdx]) continue;

            uint32_t unmet = 0;
            for (uint32_t inR : index.m_recipeMandatoryInputs[rIdx]) {
                if (resDist[inR] == kInfDist) ++unmet;
            }
            recUnmet[rIdx] = unmet;
            if (unmet == 0 && !index.m_recipeStaticInputs[rIdx].empty() && isRecipeAllowed(rIdx)) {
                recReachable[rIdx] = 1;
                recMaxInDist[rIdx] = 0;
                if (result.cone_trace.has_value()) {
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
                for (uint32_t outR : index.m_recipeStaticOutputs[rIdx]) {
                    recordResourceDist(outR, 1);
                }
            }
        }

        while (!fwdQ.empty()) {
            if (isCancelled(cancelFlag)) {
                result.status = GeneratorStatus::Cancelled;
                finalizeTiming();
                return result;
            }
            const uint32_t ri = fwdQ.front();
            fwdQ.pop();
            const uint32_t d = resDist[ri];
            if (unreachedTargets == 0 && d > maxTargetDist) {
                break;
            }

            for (uint32_t rIdx : index.m_consumersOf[ri]) {
                if (recUnmet[rIdx] == 0) continue;
                const auto& mand = index.m_recipeMandatoryInputs[rIdx];
                if (!std::binary_search(mand.begin(), mand.end(), ri)) continue;
                recMaxInDist[rIdx] = std::max(recMaxInDist[rIdx], d);
                if (--recUnmet[rIdx] == 0) {
                    if (!isRecipeAllowed(rIdx)) continue;
                    recReachable[rIdx] = 1;
                    const uint32_t outD = recMaxInDist[rIdx] + 1;
                    for (uint32_t outR : index.m_recipeStaticOutputs[rIdx]) {
                        recordResourceDist(outR, outD);
                    }
                }
            }
        }

        if (result.cone_trace.has_value()) {
            result.cone_trace->max_target_dist = maxTargetDist;
            result.cone_trace->unreached_targets_in_fwd_bfs = unreachedTargets;
            for (const auto& t : targets) {
                const bool reached = (resDist[t.res_idx] != kInfDist);
                result.cone_trace->target_dists.push_back(GeneratorConeTraceTargetDist{
                    t.res_id,
                    reached ? resDist[t.res_idx] : 0u,
                    reached
                });
            }
        }

        // Reset backward cone containers and run 2-phase guided hub-capped expansion
        std::fill(inBackRes.begin(), inBackRes.end(), 0);
        std::fill(inBackRec.begin(), inBackRec.end(), 0);
        backConeResources.clear();
        backConeRecipes.clear();
        std::queue<uint32_t> emptyQ;
        bfsQueue.swap(emptyQ);

        std::vector<uint8_t> expandedRes(numRes, 0);

        struct RankedProd {
            uint32_t rIdx = 0;
            uint32_t maxInDist = 0;
            uint32_t sumInDist = 0;
            uint8_t nonExtRaw = 0;
            uint8_t multiOut = 0;
            uint8_t inCount = 0;
        };

        auto collectRankedProducers = [&](uint32_t resIdx, uint32_t maxAllowedInDist,
                                          size_t cap, std::vector<RankedProd>& out) {
            out.clear();
            for (uint32_t rIdx : index.m_producersOf[resIdx]) {
                if (inBackRec[rIdx] || index.m_isExtractorRecipe[rIdx]) continue;
                if (!recReachable[rIdx]) continue;
                if (recMaxInDist[rIdx] > maxAllowedInDist) continue;
                uint32_t sumD = 0;
                uint8_t nonExt = 0;
                for (uint32_t inR : index.m_recipeStaticInputs[rIdx]) {
                    if (resDist[inR] < kInfDist) sumD += resDist[inR];
                    if (index.isNaturalRaw(inR) && index.packHasExtractors() && index.extractorsOf(inR).empty()) {
                        nonExt = 1;
                    }
                }
                out.push_back(RankedProd{
                    rIdx,
                    recMaxInDist[rIdx],
                    sumD,
                    nonExt,
                    static_cast<uint8_t>(index.m_recipeStaticOutputs[rIdx].size() > 1 ? 1 : 0),
                    static_cast<uint8_t>(std::min<size_t>(255, index.m_recipeStaticInputs[rIdx].size()))
                });
            }
            auto cmp = [](const RankedProd& a, const RankedProd& b) {
                if (a.maxInDist != b.maxInDist) return a.maxInDist < b.maxInDist;
                if (a.nonExtRaw != b.nonExtRaw) return a.nonExtRaw < b.nonExtRaw;
                if (a.multiOut != b.multiOut) return a.multiOut < b.multiOut;
                if (a.inCount != b.inCount) return a.inCount < b.inCount;
                if (a.sumInDist != b.sumInDist) return a.sumInDist < b.sumInDist;
                return a.rIdx < b.rIdx;
            };
            if (out.size() > cap) {
                std::partial_sort(out.begin(), out.begin() + cap, out.end(), cmp);
                out.resize(cap);
            } else {
                std::sort(out.begin(), out.end(), cmp);
            }
        };

        auto shouldStopExpansionAt = [&](uint32_t resIdx) -> bool {
            const bool isUnlimitedNoCustomWeight =
                availInput[resIdx] && inputUnlimited[resIdx] && !inputCustomWeight[resIdx].has_value();
            if (req.auto_raw_inputs && index.isNaturalRaw(resIdx) && isUnlimitedNoCustomWeight) {
                return true;
            }
            if (!isTargetRes[resIdx] && !index.isNaturalRaw(resIdx) && isUnlimitedNoCustomWeight) {
                return true;
            }
            return false;
        };

        std::vector<RankedProd> ranked;
        ranked.reserve(64);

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

            collectRankedProducers(resIdx, myD - 1, kLargeConeSpineFanout, ranked);
            for (const auto& rp : ranked) {
                if (inBackRec[rp.rIdx]) continue;
                inBackRec[rp.rIdx] = 1;
                backConeRecipes.push_back(rp.rIdx);
                for (uint32_t inR : index.m_recipeStaticInputs[rp.rIdx]) {
                    pushSpineRes(inR);
                }
                for (const auto& ep : index.m_recipeExtraPorts[rp.rIdx]) {
                    if (ep.is_input && !blacklistedMachines[ep.machine_idx]) {
                        pushSpineRes(ep.res_idx);
                    }
                }
            }
        }

        // Phase B: Bounded alternate expansion (allows up to +1 depth slack over shortest path)
        std::vector<uint8_t> altExpanded(numRes, 0);
        std::queue<uint32_t> altQ;
        for (const auto& t : targets) {
            altExpanded[t.res_idx] = 1;
            altQ.push(t.res_idx);
        }
        while (!altQ.empty() && backConeRecipes.size() < kLargeConeAlternateBudget) {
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

            collectRankedProducers(resIdx, myD, kLargeConePerResFanout, ranked);
            for (const auto& rp : ranked) {
                if (backConeRecipes.size() >= kLargeConeAlternateBudget) break;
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
                for (const auto& ep : index.m_recipeExtraPorts[rp.rIdx]) {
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

            collectRankedProducers(resIdx, myD - 1, /*cap=*/1, ranked);
            for (const auto& rp : ranked) {
                if (inBackRec[rp.rIdx]) continue;
                inBackRec[rp.rIdx] = 1;
                backConeRecipes.push_back(rp.rIdx);
                for (uint32_t inR : index.m_recipeStaticInputs[rp.rIdx]) {
                    pushSpineRes(inR);
                }
                for (const auto& ep : index.m_recipeExtraPorts[rp.rIdx]) {
                    if (ep.is_input && !blacklistedMachines[ep.machine_idx]) {
                        pushSpineRes(ep.res_idx);
                    }
                }
            }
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
    std::vector<uint8_t> aliveRec(numRec, 0);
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
        for (const auto& ep : index.m_recipeExtraPorts[rIdx]) {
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
        for (const auto& grp : index.m_recipeParamInputGroups[rIdx]) {
            if (grp.allow_none) continue;
            for (uint32_t candRes : grp.candidate_res_indices) {
                coneConsumers[candRes].push_back(rIdx);
            }
        }
        for (const auto& ep : index.m_recipeExtraPorts[rIdx]) {
            if (ep.is_input && !blacklistedMachines[ep.machine_idx]) {
                coneConsumers[ep.res_idx].push_back(rIdx);
            }
        }
    }
    for (auto& [_, vec] : coneConsumers) {
        sortUnique(vec);
    }

    std::vector<uint8_t> producible(numRes, 0);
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
        if (!index.m_recipeHasAnyExtraInput[rIdx]) return false;
        const gamedata::Recipe& rec = pkg->recipes[rIdx];
        bool anyMachineSurvives = false;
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
            for (const auto& epDef : prof->extra_ports) {
                if (epDef.dir == "out") continue;
                if (!boolOrExprIsUnconditionallyTrue(epDef.enabled)) continue;
                if (epDef.resource.has_value()) {
                    auto rit = index.m_resourceIdToIdx.find(*epDef.resource);
                    if (rit != index.m_resourceIdToIdx.end() && !producible[rit->second]) {
                        machineBlocked = true;
                        break;
                    }
                } else if (epDef.resource_param.has_value()) {
                    const gamedata::ParameterDef* pdef = pkg->findParameter(*epDef.resource_param);
                    if (pdef != nullptr && !pdef->allow_none && !pdef->candidate_resources.empty()) {
                        bool anyCandProd = false;
                        for (const std::string& cid : pdef->candidate_resources) {
                            auto rit = index.m_resourceIdToIdx.find(cid);
                            if (rit != index.m_resourceIdToIdx.end() && producible[rit->second]) {
                                anyCandProd = true;
                                break;
                            }
                        }
                        if (!anyCandProd) {
                            machineBlocked = true;
                            break;
                        }
                    }
                }
            }
            if (!machineBlocked) {
                anyMachineSurvives = true;
                break;
            }
        }
        return !anyMachineSurvives;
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
    result.stats.forward_cone_recipes = forwardConeRecipes.size();

    // Helper: Build Tier 1 Structural Reachability Diagnostics
    auto buildTier1StructuralDiagnostics = [&](const std::vector<uint32_t>& unreachableTargets,
                                               const std::unordered_map<uint32_t, std::string>* evalBlockMsgs) {
        result.status = GeneratorStatus::Infeasible;
        result.infeasibility.tier = 1;
        result.infeasibility.max_achievable_saturation = 0.0;

        for (uint32_t targetIdx : unreachableTargets) {
            const std::string targetName = resourceDisplayName(*pkg, pkg->resources[targetIdx].id);

            std::vector<uint32_t> blacklistedRecHits;
            std::vector<std::string> blacklistedMachHits;
            std::vector<uint32_t> disabledInputHits;
            std::vector<uint32_t> strictMissingRawHits;
            std::vector<std::string> filterBlockHits;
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

                for (uint32_t rIdx : index.m_producersOf[curRes]) {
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
                        filterBlockHits.push_back(
                            (fit != recipeFilterBlockLabel.end() && !fit->second.empty())
                                ? fit->second
                                : std::string("active filter"));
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
                            for (const auto& ep : index.m_recipeExtraPorts[rIdx]) {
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
            std::sort(filterBlockHits.begin(), filterBlockHits.end());
            filterBlockHits.erase(
                std::unique(filterBlockHits.begin(), filterBlockHits.end()),
                filterBlockHits.end());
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
            if (!filterBlockHits.empty()) {
                if (diag.summary.empty()) {
                    diag.summary = "Target '" + targetName + "' is excluded by active pack filter (" +
                                   filterBlockHits.front() + ").";
                } else {
                    detailParts.push_back("Blocked by pack filter: " + filterBlockHits.front());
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
                    diag.summary = "Target '" + targetName + "' is hidden by current Project Globals.";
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

    // Pre-LP Early Exit -> Tier 1 Structural Infeasibility
    {
        std::vector<uint32_t> unreachableTargets;
        for (const auto& t : targets) {
            if (!producible[t.res_idx]) {
                unreachableTargets.push_back(t.res_idx);
            }
        }
        if (!unreachableTargets.empty()) {
            result.stats.prune_time_ms = absl::ToDoubleMilliseconds(absl::Now() - tPruneStart);
            buildTier1StructuralDiagnostics(unreachableTargets, nullptr);
            finalizeTiming();
            return result;
        }
    }

    // Pass 3: Bounded Byproduct Recycling & Disposal Closure
    std::vector<uint8_t> inConeRes(numRes, 0);
    std::vector<uint32_t> byproductResources;
    std::vector<uint8_t> isByproductRes(numRes, 0);

    for (const auto& t : targets) {
        inConeRes[t.res_idx] = 1;
    }
    for (uint32_t rIdx : forwardConeRecipes) {
        for (uint32_t inRes : index.m_recipeStaticInputs[rIdx]) {
            inConeRes[inRes] = 1;
        }
        for (const auto& ep : index.m_recipeExtraPorts[rIdx]) {
            if (ep.is_input && !blacklistedMachines[ep.machine_idx]) {
                inConeRes[ep.res_idx] = 1;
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

    std::vector<uint32_t> finalConeRecipes = forwardConeRecipes;
    size_t addedRecycling = 0;
    const size_t recyclingBudget = largeConeMode ? kMaxRecyclingRecipesLarge : kMaxRecyclingRecipes;

    // 3b: Up to 2-hop byproduct recycling loops feeding back into the active cone
    {
        std::vector<uint8_t> hop1OutFlag(numRes, 0);
        std::unordered_map<uint32_t, std::vector<uint32_t>> hop1ProducersByRes;
        std::vector<uint32_t> hop1OutList;

        for (uint32_t bypRes : byproductResources) {
            if (isCancelled(cancelFlag)) {
                result.status = GeneratorStatus::Cancelled;
                finalizeTiming();
                return result;
            }
            if (addedRecycling >= recyclingBudget) break;
            if (largeConeMode &&
                req.byproduct_policy != GeneratorByproductPolicy::ForbidExcess &&
                index.m_consumersOf[bypRes].size() > 64) {
                continue;
            }
            for (uint32_t rIdx : index.m_consumersOf[bypRes]) {
                if (addedRecycling >= recyclingBudget) break;
                if (aliveRec[rIdx] || index.m_isExtractorRecipe[rIdx] || index.m_isDisposalRecipe[rIdx]) {
                    continue;
                }
                if (!isRecipeAllowed(rIdx)) continue;
                if (!recipeInputsAvailableForClosure(rIdx, nullptr)) continue;

                recipeOutputsForCone(rIdx, tmpOuts);
                bool feedsBackDirect = false;
                for (uint32_t outRes : tmpOuts) {
                    if (inConeRes[outRes]) {
                        feedsBackDirect = true;
                        break;
                    }
                }
                if (feedsBackDirect) {
                    aliveRec[rIdx] = 1;
                    finalConeRecipes.push_back(rIdx);
                    ++addedRecycling;
                    const bool recMultiOut = (tmpOuts.size() > 1);
                    for (uint32_t outRes : tmpOuts) {
                        inConeRes[outRes] = 1;
                        producible[outRes] = 1;
                        if (recMultiOut && !isTargetRes[outRes] && !isByproductRes[outRes]) {
                            isByproductRes[outRes] = 1;
                            byproductResources.push_back(outRes);
                        }
                    }
                } else {
                    for (uint32_t outRes : tmpOuts) {
                        if (!hop1OutFlag[outRes]) {
                            hop1OutFlag[outRes] = 1;
                            hop1OutList.push_back(outRes);
                        }
                        hop1ProducersByRes[outRes].push_back(rIdx);
                    }
                }
            }
        }

        // Hop 2: check if a second recipe converts a hop-1 output back into inConeRes
        for (uint32_t midRes : hop1OutList) {
            if (addedRecycling >= recyclingBudget) break;
            if (largeConeMode && index.m_consumersOf[midRes].size() > 64) continue;
            for (uint32_t r2Idx : index.m_consumersOf[midRes]) {
                if (addedRecycling >= recyclingBudget) break;
                if (aliveRec[r2Idx] || index.m_isExtractorRecipe[r2Idx] || index.m_isDisposalRecipe[r2Idx]) {
                    continue;
                }
                if (!isRecipeAllowed(r2Idx)) continue;
                if (!recipeInputsAvailableForClosure(r2Idx, &hop1OutFlag)) continue;

                recipeOutputsForCone(r2Idx, tmpOuts);
                bool feedsBack = false;
                for (uint32_t outRes : tmpOuts) {
                    if (inConeRes[outRes]) {
                        feedsBack = true;
                        break;
                    }
                }
                if (!feedsBack) continue;

                aliveRec[r2Idx] = 1;
                finalConeRecipes.push_back(r2Idx);
                ++addedRecycling;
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

    sortUnique(finalConeRecipes);
    result.stats.final_cone_recipes = finalConeRecipes.size();
    result.stats.prune_time_ms = absl::ToDoubleMilliseconds(absl::Now() - tPruneStart);

    if (result.cone_trace.has_value()) {
        constexpr size_t kMaxTracedFinalRecipes = 512;
        const size_t nTrace = std::min(finalConeRecipes.size(), kMaxTracedFinalRecipes);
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

    std::vector<EvaluatedCandidate> candidates;
    candidates.reserve(finalConeRecipes.size() * 2);
    std::unordered_map<uint32_t, std::string> evalBlockMsgs;
    size_t evalCounter = 0;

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

        bool hasActiveStaticIn = false;
        bool hasActiveAnyIn = false;
        bool hasActiveAnyOut = false;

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
                }
            } else {
                cand.out_amounts[resIdx] += ep.amount_per_craft;
                hasActiveAnyOut = true;
            }
        }

        if (cand.ports.empty()) {
            return;
        }

        cand.is_extractor = (!hasActiveStaticIn && hasActiveAnyOut);
        cand.is_disposal = (hasActiveAnyIn && !hasActiveAnyOut);

        if (cand.is_extractor && !req.include_extractor_nodes) {
            return;
        }
        if (cand.is_disposal && !req.allow_disposal_sinks) {
            return;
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

        outList.push_back(std::move(cand));
    };

    for (uint32_t rIdx : finalConeRecipes) {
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

        std::vector<EvaluatedCandidate> recipeCands;
        recipeCands.reserve(candidateMachines.size());

        for (const std::string& machId : candidateMachines) {
            if ((++evalCounter & 255u) == 0 && isCancelled(cancelFlag)) {
                result.status = GeneratorStatus::Cancelled;
                finalizeTiming();
                return result;
            }

            const auto mit = pkg->machine_index.find(machId);
            if (mit == pkg->machine_index.end()) continue;
            const uint32_t mIdx = static_cast<uint32_t>(mit->second);
            const gamedata::Machine& mach = pkg->machines[mIdx];
            const gamedata::Profile* prof = pkg->findProfile(mach.profile);
            const bool isPreferred = (preferredMachineRank.count(machId) > 0);

            auto params = gamedata::resolveInitialNodeParams(*pkg, machId, rec.id, &globals);
            gamedata::NodeEval baseEval = gamedata::evaluateNode(*pkg, machId, rec.id, params, globals);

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
                            anyChanged = true;
                            break;
                        }
                        case gamedata::ParameterType::Bool: {
                            if (!ov.isBool()) break;
                            params[pid] = ov;
                            anyChanged = true;
                            break;
                        }
                        case gamedata::ParameterType::Enum: {
                            if (ov.isNull() && pdef->allow_none) {
                                params[pid] = gamedata::ParamValue::null();
                                anyChanged = true;
                            } else if (ov.isString() && uiIt != baseEval.param_ui.end()) {
                                const auto& allowed = uiIt->second.allowed_options;
                                if (std::find(allowed.begin(), allowed.end(), ov.asString()) != allowed.end()) {
                                    params[pid] = ov;
                                    anyChanged = true;
                                }
                            }
                            break;
                        }
                        case gamedata::ParameterType::ResourceChoice: {
                            if (ov.isNull() && pdef->allow_none) {
                                params[pid] = gamedata::ParamValue::null();
                                anyChanged = true;
                            } else if (ov.isString() && uiIt != baseEval.param_ui.end()) {
                                const auto& allowed = uiIt->second.allowed_resources;
                                if (std::find(allowed.begin(), allowed.end(), ov.asString()) != allowed.end()) {
                                    params[pid] = ov;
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
                                anyChanged = true;
                            }
                            break;
                        }
                    }
                }
                if (anyChanged) {
                    baseEval = gamedata::evaluateNode(*pkg, machId, rec.id, params, globals);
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
                extractCandidate(rIdx, mIdx, machId, params, baseEval, isPreferred, isAlt, recipeCands);
            } else {
                // Build bounded list of valid resource_choice parameter assignments (<= kMaxResourceChoiceVariants)
                std::vector<std::unordered_map<std::string, gamedata::ParamValue>> paramVariants;
                paramVariants.push_back(params);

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
                    for (const auto& baseP : paramVariants) {
                        for (const std::string& rid : filtered) {
                            if (nextVariants.size() >= kMaxResourceChoiceVariants) break;
                            auto copy = baseP;
                            copy[pid] = gamedata::ParamValue::string(rid);
                            nextVariants.push_back(std::move(copy));
                        }
                        if (nextVariants.size() >= kMaxResourceChoiceVariants) break;
                    }
                    if (!nextVariants.empty()) {
                        paramVariants = std::move(nextVariants);
                    }
                }

                for (size_t vi = 0; vi < paramVariants.size(); ++vi) {
                    const gamedata::NodeEval variantEval = (vi == 0 && paramVariants[vi] == params)
                        ? baseEval
                        : gamedata::evaluateNode(*pkg, machId, rec.id, paramVariants[vi], globals);
                    extractCandidate(rIdx, mIdx, machId, paramVariants[vi], variantEval, isPreferred, isAlt, recipeCands);
                }
            }
        }

        // Safe dominance pruning within the same recipe
        for (size_t i = 0; i < recipeCands.size(); ++i) {
            bool dominated = false;
            for (size_t j = 0; j < recipeCands.size(); ++j) {
                if (i == j) continue;
                if (candidateDominates(recipeCands[j], recipeCands[i], index.m_linearMetrics)) {
                    dominated = true;
                    break;
                }
            }
            if (!dominated) {
                candidates.push_back(std::move(recipeCands[i]));
            }
        }
    }

    result.stats.evaluated_candidates = candidates.size();
    result.stats.eval_time_ms = absl::ToDoubleMilliseconds(absl::Now() - tEvalStart);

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
    const absl::Time tLpStart = absl::Now();

    // Build compact cone resource table
    std::vector<uint32_t> coneResources;
    std::vector<int32_t> resToConeSlot(numRes, -1);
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
    std::vector<double> demandByCone(numConeRes, 0.0);
    for (const auto& t : targets) {
        demandByCone[static_cast<size_t>(resToConeSlot[t.res_idx])] = t.rate_per_s;
    }

    // Determine extractor-only natural raws vs external supply variables u_i
    std::vector<std::vector<size_t>> extractorsByCone(numConeRes);
    for (size_t k = 0; k < numCands; ++k) {
        if (!candidates[k].is_extractor) continue;
        for (const auto& [resIdx, amt] : candidates[k].out_amounts) {
            if (amt > kZeroEps) {
                extractorsByCone[static_cast<size_t>(resToConeSlot[resIdx])].push_back(k);
            }
        }
    }

    std::vector<uint8_t> hasExternalVar(numConeRes, 0);
    for (size_t c = 0; c < numConeRes; ++c) {
        const uint32_t resIdx = coneResources[c];
        const bool useExtractorOnly =
            req.include_extractor_nodes &&
            index.isNaturalRaw(resIdx) &&
            !extractorsByCone[c].empty();
        if (availInput[resIdx] && !useExtractorOnly) {
            hasExternalVar[c] = 1;
        }
    }

    // Geometric mean rate scaling for GLOP conditioning
    double logRateSum = 0.0;
    size_t rateSampleCount = 0;
    for (const auto& t : targets) {
        if (t.rate_per_s > 0.0 && std::isfinite(t.rate_per_s)) {
            logRateSum += std::log(t.rate_per_s);
            ++rateSampleCount;
        }
    }
    for (size_t c = 0; c < numConeRes; ++c) {
        const uint32_t resIdx = coneResources[c];
        if (availInput[resIdx] && !inputUnlimited[resIdx] &&
            inputCap[resIdx] > 0.0 && std::isfinite(inputCap[resIdx])) {
            logRateSum += std::log(inputCap[resIdx]);
            ++rateSampleCount;
        }
    }
    double rateScale = 1.0;
    if (rateSampleCount > 0) {
        const double s = std::exp(logRateSum / static_cast<double>(rateSampleCount));
        if (std::isfinite(s) && s > 0.0) {
            rateScale = std::clamp(s, 1e-9, 1e9);
        }
    }

    // Precompute column-scaled net stoichiometry rows: coneSlot -> [(candIdx, netCoeff / colScale[k])].
    // Normalizing each candidate column by its characteristic stoichiometric magnitude before row scaling
    // prevents high-parallel candidates (e.g. 1e11 fluid/item amounts) from inflating rowScale[c] and
    // crushing normal recipes / u_c / s_c in the same row to ~1e-12.
    std::vector<double> colScale(numCands, 1.0);
    std::vector<std::vector<std::pair<size_t, double>>> rowNetTerms(numConeRes);
    std::vector<double> rowScale(numConeRes, 1.0);
    for (size_t k = 0; k < numCands; ++k) {
        const auto& cand = candidates[k];
        std::map<uint32_t, double> net;
        for (const auto& [resIdx, amt] : cand.out_amounts) net[resIdx] += amt;
        for (const auto& [resIdx, amt] : cand.in_amounts) net[resIdx] -= amt;

        double maxAbsNet = 0.0;
        for (const auto& [resIdx, coeff] : net) {
            if (std::abs(coeff) <= 1e-12) continue;
            maxAbsNet = std::max(maxAbsNet, std::abs(coeff));
        }
        if (cand.is_extractor) {
            for (const auto& [resIdx, amt] : cand.out_amounts) {
                if (amt > 1e-12) {
                    maxAbsNet = std::max(maxAbsNet, amt);
                }
            }
        }
        if (maxAbsNet > 0.0 && std::isfinite(maxAbsNet)) {
            colScale[k] = maxAbsNet;
        }
        const double invColScale = 1.0 / colScale[k];

        for (const auto& [resIdx, coeff] : net) {
            if (std::abs(coeff) <= 1e-12) continue;
            const size_t c = static_cast<size_t>(resToConeSlot[resIdx]);
            const double scaledCoeff = coeff * invColScale;
            rowNetTerms[c].emplace_back(k, scaledCoeff);
            rowScale[c] = std::max(rowScale[c], std::abs(scaledCoeff));
        }
    }

    if (result.cone_trace.has_value()) {
        result.cone_trace->lp_row_count = numConeRes;
        result.cone_trace->lp_col_count = numCands;
        if (!rowScale.empty()) {
            double minS = rowScale[0];
            double maxS = rowScale[0];
            for (double s : rowScale) {
                minS = std::min(minS, s);
                maxS = std::max(maxS, s);
            }
            result.cone_trace->lp_min_row_scale = minS;
            result.cone_trace->lp_max_row_scale = maxS;
        }
        if (!colScale.empty()) {
            double minC = colScale[0];
            double maxC = colScale[0];
            for (double s : colScale) {
                minC = std::min(minC, s);
                maxC = std::max(maxC, s);
            }
            result.cone_trace->lp_min_col_scale = minC;
            result.cone_trace->lp_max_col_scale = maxC;
        }
    }

    auto solver = createGlopSolver("ProductionGenerator");
    const double kInf = MPSolver::infinity();

    std::vector<MPVariable*> xVars(numCands, nullptr);
    for (size_t k = 0; k < numCands; ++k) {
        xVars[k] = solver->MakeNumVar(0.0, kInf, "x_" + std::to_string(k));
    }

    std::vector<MPVariable*> uVars(numConeRes, nullptr);
    std::vector<MPVariable*> sVars(numConeRes, nullptr);
    for (size_t c = 0; c < numConeRes; ++c) {
        const uint32_t resIdx = coneResources[c];
        if (hasExternalVar[c]) {
            const double ub = inputUnlimited[resIdx] ? kInf : (inputCap[resIdx] / rateScale);
            uVars[c] = solver->MakeNumVar(0.0, ub, "u_" + std::to_string(c));
        }
        const bool forbidExcessHere =
            (req.byproduct_policy == GeneratorByproductPolicy::ForbidExcess) && (demandByCone[c] <= 0.0);
        sVars[c] = solver->MakeNumVar(0.0, forbidExcessHere ? 0.0 : kInf, "s_" + std::to_string(c));
    }

    // Mass-balance equalities: u'_c + sum_k (a_out - a_in) * x'_k - s'_c = D'_c
    for (size_t c = 0; c < numConeRes; ++c) {
        const double invScale = 1.0 / rowScale[c];
        const double rhs = (demandByCone[c] / rateScale) * invScale;
        MPConstraint* row = solver->MakeRowConstraint(rhs, rhs);
        if (uVars[c] != nullptr) {
            row->SetCoefficient(uVars[c], invScale);
        }
        for (const auto& [k, coeff] : rowNetTerms[c]) {
            row->SetCoefficient(xVars[k], coeff * invScale);
        }
        row->SetCoefficient(sVars[c], -invScale);
    }

    // Extractor cap coupling: u'_c + sum_{k in ext(c)} (a_out / colScale[k]) * x̃_k <= U'_c
    for (size_t c = 0; c < numConeRes; ++c) {
        if (extractorsByCone[c].empty()) continue;
        const uint32_t resIdx = coneResources[c];
        if (inputUnlimited[resIdx]) continue;
        double maxCoeff = 1.0;
        for (size_t k : extractorsByCone[c]) {
            auto it = candidates[k].out_amounts.find(resIdx);
            if (it != candidates[k].out_amounts.end()) {
                maxCoeff = std::max(maxCoeff, it->second / colScale[k]);
            }
        }
        const double invScale = 1.0 / maxCoeff;
        const double rhs = (inputCap[resIdx] / rateScale) * invScale;
        MPConstraint* capRow = solver->MakeRowConstraint(-kInf, rhs);
        if (uVars[c] != nullptr) {
            capRow->SetCoefficient(uVars[c], invScale);
        }
        for (size_t k : extractorsByCone[c]) {
            auto it = candidates[k].out_amounts.find(resIdx);
            if (it != candidates[k].out_amounts.end() && it->second > kZeroEps) {
                capRow->SetCoefficient(xVars[k], (it->second / colScale[k]) * invScale);
            }
        }
    }

    // Build the 5 non-negative linear cost term vectors
    LpTerms termsRaw;
    LpTerms termsMach;
    LpTerms termsMetric;
    LpTerms termsByp;
    LpTerms termsPars;

    for (size_t c = 0; c < numConeRes; ++c) {
        const uint32_t resIdx = coneResources[c];
        const double wNorm = resourceNormWeight(resIdx);
        const double wIn = inputCostWeight(resIdx);

        if (uVars[c] != nullptr) {
            if (wIn > 0.0) {
                termsRaw.emplace_back(uVars[c], wIn);
            }
            termsPars.emplace_back(uVars[c], std::clamp(1e-5 * wNorm, 1e-6, 1e-3));
        }
        if (sVars[c] != nullptr && sVars[c]->ub() > 0.0) {
            termsByp.emplace_back(sVars[c], wNorm);
            termsPars.emplace_back(sVars[c], std::clamp(1e-4 * wNorm, 1e-5, 1e-2));
        }
    }

    const std::string& metricId = req.objective_metric_id;
    double maxXPars = 1.0;
    for (size_t k = 0; k < numCands; ++k) {
        const auto& cand = candidates[k];
        const double prefFactor = cand.is_preferred_machine ? 0.5 : 1.0;
        const double altPenalty = cand.is_alternate ? 0.01 : 0.0;
        maxXPars = std::max(maxXPars, (cand.craft_time_s + 0.05 * prefFactor + altPenalty) / colScale[k]);
    }
    const double invMaxXPars = 1.0 / maxXPars;

    for (size_t k = 0; k < numCands; ++k) {
        const auto& cand = candidates[k];
        const double invColScale = 1.0 / colScale[k];
        termsMach.emplace_back(xVars[k], cand.craft_time_s * invColScale);

        if (cand.is_extractor) {
            double extRawCost = 0.0;
            for (const auto& [resIdx, amt] : cand.out_amounts) {
                extRawCost += inputCostWeight(resIdx) * amt;
            }
            if (extRawCost > 0.0) {
                termsRaw.emplace_back(xVars[k], extRawCost * invColScale);
            }
        }

        if (!metricId.empty()) {
            auto mit = cand.metric_per_craft.find(metricId);
            if (mit != cand.metric_per_craft.end() && mit->second > 0.0) {
                termsMetric.emplace_back(xVars[k], mit->second * invColScale);
            }
        }

        if (cand.is_disposal) {
            double sinkCost = 0.0;
            for (const auto& [resIdx, amt] : cand.in_amounts) {
                sinkCost += resourceNormWeight(resIdx) * amt;
            }
            if (sinkCost > 0.0) {
                termsByp.emplace_back(xVars[k], kDisposalSinkBypWeight * sinkCost * invColScale);
            }
        }

        const double prefFactor = cand.is_preferred_machine ? 0.5 : 1.0;
        const double altPenalty = cand.is_alternate ? 0.01 : 0.0;
        termsPars.emplace_back(xVars[k], ((cand.craft_time_s + 0.05 * prefFactor + altPenalty) * invColScale) * invMaxXPars);
    }

    auto appendScaled = [](LpTerms& dst, const LpTerms& src, double scale) {
        if (scale <= 0.0) return;
        for (const auto& [var, coeff] : src) {
            dst.emplace_back(var, coeff * scale);
        }
    };

    LpTerms primaryTerms;
    switch (req.objective) {
        case GeneratorObjectiveKind::MinimizeRawInputs:
            primaryTerms = termsRaw;
            break;
        case GeneratorObjectiveKind::MinimizeMachines:
            primaryTerms = termsMach;
            break;
        case GeneratorObjectiveKind::MinimizeMetric:
            primaryTerms = termsMetric;
            break;
        case GeneratorObjectiveKind::MinimizeByproducts:
            primaryTerms = termsByp;
            break;
        case GeneratorObjectiveKind::CustomWeighted: {
            appendScaled(primaryTerms, termsRaw, std::max(0.0, req.weights.raw_input_weight));
            appendScaled(primaryTerms, termsMach, std::max(0.0, req.weights.machine_weight));
            appendScaled(primaryTerms, termsMetric, std::max(0.0, req.weights.metric_weight));
            appendScaled(primaryTerms, termsByp, std::max(0.0, req.weights.byproduct_weight));
            if (primaryTerms.empty()) {
                primaryTerms = termsPars;
            }
            break;
        }
    }

    // Order lexicographic stages (Stage 1 -> Stage 2 -> Stage 3)
    LpTerms stage1Terms;
    LpTerms stage2Terms;
    if (req.objective == GeneratorObjectiveKind::MinimizeByproducts) {
        stage1Terms = termsByp;
        stage2Terms = termsRaw;
    } else if (req.byproduct_policy == GeneratorByproductPolicy::MinimizeStrict &&
               req.objective != GeneratorObjectiveKind::CustomWeighted) {
        stage1Terms = termsByp;
        stage2Terms = primaryTerms;
    } else if (req.objective == GeneratorObjectiveKind::CustomWeighted &&
               req.weights.byproduct_weight > 0.0) {
        stage1Terms = primaryTerms;
        // Stage 2 skipped when byproduct weight is already part of CustomWeighted Stage 1
    } else {
        stage1Terms = primaryTerms;
        stage2Terms = termsByp;
    }

    // Solve Stage 1
    double stage1Obj = 0.0;
    const MPSolver::ResultStatus st1 = solveMinimizeStage(*solver, stage1Terms, stage1Obj);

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
                    const double ub = inputUnlimited[resIdx] ? kInf : (inputCap[resIdx] / rateScale);
                    au[c] = probeA->MakeNumVar(0.0, ub, "u_" + std::to_string(c));
                }
                const bool forbidExcessHere =
                    (req.byproduct_policy == GeneratorByproductPolicy::ForbidExcess) && (demandByCone[c] <= 0.0);
                as[c] = probeA->MakeNumVar(0.0, forbidExcessHere ? 0.0 : kInf, "s_" + std::to_string(c));
            }
            MPVariable* varS = probeA->MakeNumVar(0.0, 1.0, "S");

            for (size_t c = 0; c < numConeRes; ++c) {
                const double invScale = 1.0 / rowScale[c];
                MPConstraint* row = probeA->MakeRowConstraint(0.0, 0.0);
                if (au[c] != nullptr) row->SetCoefficient(au[c], invScale);
                for (const auto& [k, coeff] : rowNetTerms[c]) {
                    row->SetCoefficient(ax[k], coeff * invScale);
                }
                row->SetCoefficient(as[c], -invScale);
                if (demandByCone[c] > 0.0) {
                    row->SetCoefficient(varS, -(demandByCone[c] / rateScale) * invScale);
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
                    if (it != candidates[k].out_amounts.end()) maxCoeff = std::max(maxCoeff, it->second / colScale[k]);
                }
                const double invScale = 1.0 / maxCoeff;
                MPConstraint* capRow = probeA->MakeRowConstraint(-kInf, (inputCap[resIdx] / rateScale) * invScale);
                if (au[c] != nullptr) capRow->SetCoefficient(au[c], invScale);
                for (size_t k : extractorsByCone[c]) {
                    auto it = candidates[k].out_amounts.find(resIdx);
                    if (it != candidates[k].out_amounts.end() && it->second > kZeroEps) {
                        capRow->SetCoefficient(ax[k], (it->second / colScale[k]) * invScale);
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
                    const double ub = inputUnlimited[resIdx] ? kInf : (inputCap[resIdx] / rateScale);
                    bu[c] = probeB->MakeNumVar(0.0, ub, "u_" + std::to_string(c));
                }
                // Elastic input slack on capped, disabled, or strict-excluded raw resources
                const bool isCapped = availInput[resIdx] && !inputUnlimited[resIdx];
                const bool isDisabledOrStrictRaw =
                    disabledInput[resIdx] || (!req.auto_raw_inputs && index.isNaturalRaw(resIdx) && !availInput[resIdx]);
                if (isCapped || isDisabledOrStrictRaw) {
                    bDeltaIn[c] = probeB->MakeNumVar(0.0, kInf, "din_" + std::to_string(c));
                }

                const bool forbidExcessHere =
                    (req.byproduct_policy == GeneratorByproductPolicy::ForbidExcess) && (demandByCone[c] <= 0.0);
                if (forbidExcessHere) {
                    bDeltaByp[c] = probeB->MakeNumVar(0.0, kInf, "dbyp_" + std::to_string(c));
                    bs[c] = bDeltaByp[c];
                } else {
                    bs[c] = probeB->MakeNumVar(0.0, kInf, "s_" + std::to_string(c));
                }
            }

            for (size_t c = 0; c < numConeRes; ++c) {
                const double invScale = 1.0 / rowScale[c];
                const double rhs = (demandByCone[c] / rateScale) * invScale;
                MPConstraint* row = probeB->MakeRowConstraint(rhs, rhs);
                if (bu[c] != nullptr) row->SetCoefficient(bu[c], invScale);
                if (bDeltaIn[c] != nullptr) row->SetCoefficient(bDeltaIn[c], invScale);
                for (const auto& [k, coeff] : rowNetTerms[c]) {
                    row->SetCoefficient(bx[k], coeff * invScale);
                }
                row->SetCoefficient(bs[c], -invScale);
            }

            for (size_t c = 0; c < numConeRes; ++c) {
                if (extractorsByCone[c].empty()) continue;
                const uint32_t resIdx = coneResources[c];
                if (inputUnlimited[resIdx]) continue;
                double maxCoeff = 1.0;
                for (size_t k : extractorsByCone[c]) {
                    auto it = candidates[k].out_amounts.find(resIdx);
                    if (it != candidates[k].out_amounts.end()) maxCoeff = std::max(maxCoeff, it->second / colScale[k]);
                }
                const double invScale = 1.0 / maxCoeff;
                const double rhs = (inputCap[resIdx] / rateScale) * invScale;
                MPConstraint* capRow = probeB->MakeRowConstraint(-kInf, rhs);
                if (bu[c] != nullptr) capRow->SetCoefficient(bu[c], invScale);
                for (size_t k : extractorsByCone[c]) {
                    auto it = candidates[k].out_amounts.find(resIdx);
                    if (it != candidates[k].out_amounts.end() && it->second > kZeroEps) {
                        capRow->SetCoefficient(bx[k], (it->second / colScale[k]) * invScale);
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
                    objB->SetCoefficient(bDeltaIn[c], mult * wNorm);
                }
                if (bDeltaByp[c] != nullptr) {
                    objB->SetCoefficient(bDeltaByp[c], 100.0 * wNorm);
                }
            }
            for (size_t k = 0; k < numCands; ++k) {
                objB->SetCoefficient(bx[k], 1e-5 * (candidates[k].craft_time_s / colScale[k]));
            }

            if (solveGlopWithRetry(*probeB) == MPSolver::OPTIMAL) {
                probeBSolved = true;
                for (size_t c = 0; c < numConeRes; ++c) {
                    const uint32_t resIdx = coneResources[c];
                    const std::string& rid = pkg->resources[resIdx].id;
                    const std::string rName = resourceDisplayName(*pkg, rid);

                    if (bDeltaIn[c] != nullptr) {
                        const double deficit = bDeltaIn[c]->solution_value() * rateScale;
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
                        const double excess = bDeltaByp[c]->solution_value() * rateScale;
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
                    const double ub = inputUnlimited[resIdx] ? kInf : (inputCap[resIdx] / rateScale);
                    cu[c] = probeC->MakeNumVar(0.0, ub, "u_" + std::to_string(c));
                }
                const bool forbidExcessHere =
                    (req.byproduct_policy == GeneratorByproductPolicy::ForbidExcess) && (demandByCone[c] <= 0.0);
                cs[c] = probeC->MakeNumVar(0.0, forbidExcessHere ? 0.0 : kInf, "s_" + std::to_string(c));
                cPos[c] = probeC->MakeNumVar(0.0, kInf, "ep_" + std::to_string(c));
                cNeg[c] = probeC->MakeNumVar(0.0, kInf, "en_" + std::to_string(c));

                const double invScale = 1.0 / rowScale[c];
                const double rhs = (demandByCone[c] / rateScale) * invScale;
                MPConstraint* row = probeC->MakeRowConstraint(rhs, rhs);
                if (cu[c] != nullptr) row->SetCoefficient(cu[c], invScale);
                for (const auto& [k, coeff] : rowNetTerms[c]) {
                    row->SetCoefficient(cx[k], coeff * invScale);
                }
                row->SetCoefficient(cs[c], -invScale);
                row->SetCoefficient(cPos[c], invScale);
                row->SetCoefficient(cNeg[c], -invScale);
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
                    const double err = (cPos[c]->solution_value() + cNeg[c]->solution_value()) * rateScale;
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
            if (req.byproduct_policy == GeneratorByproductPolicy::ForbidExcess) {
                diag.fixes.push_back(GeneratorFixAction{
                    GeneratorFixKind::AllowByproductExcess, {}, "Allow byproduct excess", 0.0
                });
            }
            result.infeasibility.diagnostics.push_back(std::move(diag));
        }

        result.stats.lp_time_ms = absl::ToDoubleMilliseconds(absl::Now() - tLpStart);
        finalizeTiming();
        return result;
    }

    if (st1 != MPSolver::OPTIMAL) {
        result.status = GeneratorStatus::Error;
        result.error_message = "GLOP LP Stage 1 failed with status " + std::to_string(static_cast<int>(st1)) + ".";
        result.stats.lp_time_ms = absl::ToDoubleMilliseconds(absl::Now() - tLpStart);
        finalizeTiming();
        return result;
    }

    result.lp_primary_objective = stage1Obj * rateScale;

    if (isCancelled(cancelFlag)) {
        result.status = GeneratorStatus::Cancelled;
        finalizeTiming();
        return result;
    }

    // Snapshot verified OPTIMAL primal values so tie-break stages (Stage 2 / Stage 3) can recover
    // cleanly if GLOP encounters degenerate ABNORMAL/IMPRECISE status on razor-thin lock rows.
    auto cleanSol = [&](const MPVariable* var) -> double {
        if (!var) return 0.0;
        const double scaled = var->solution_value();
        if (!std::isfinite(scaled) || std::abs(scaled) <= kScaledZeroEps) {
            return 0.0;
        }
        const double raw = scaled * rateScale;
        return (std::abs(raw) <= kZeroEps) ? 0.0 : raw;
    };
    auto cleanXSol = [&](const MPVariable* var, double cScale) -> double {
        if (!var) return 0.0;
        const double scaled = var->solution_value();
        if (!std::isfinite(scaled) || std::abs(scaled) <= kScaledZeroEps) {
            return 0.0;
        }
        const double flowRate = scaled * rateScale;
        if (std::abs(flowRate) <= kZeroEps) {
            return 0.0;
        }
        return flowRate / cScale;
    };

    std::vector<double> xSol(numCands, 0.0);
    std::vector<double> uSol(numConeRes, 0.0);
    std::vector<double> sSol(numConeRes, 0.0);

    auto snapshotCurrentSolution = [&]() {
        for (size_t k = 0; k < numCands; ++k) xSol[k] = cleanXSol(xVars[k], colScale[k]);
        for (size_t c = 0; c < numConeRes; ++c) {
            uSol[c] = cleanSol(uVars[c]);
            sSol[c] = cleanSol(sVars[c]);
        }
    };

    snapshotCurrentSolution();

    // Lock Stage 1 (reduced-cost zero-fixing + objective cap) & run Stage 2 (if non-empty)
    fixZeroVariablesByReducedCost(xVars, uVars, sVars, std::max(1.0, std::abs(solver->Objective().Value())));
    const StageLockHandle lock1 = lockMinimizeStage(*solver, stage1Terms, stage1Obj);
    StageLockHandle lock2;

    if (!stage2Terms.empty()) {
        double stage2Obj = 0.0;
        MPSolver::ResultStatus st2 = solveMinimizeStage(*solver, stage2Terms, stage2Obj);
        if (st2 == MPSolver::ABNORMAL && lock1.constraint != nullptr) {
            lock1.relax(1e-5, 1e-9);
            st2 = solveMinimizeStage(*solver, stage2Terms, stage2Obj);
        }
        if (st2 == MPSolver::OPTIMAL) {
            snapshotCurrentSolution();
            fixZeroVariablesByReducedCost(xVars, uVars, sVars, std::max(1.0, std::abs(solver->Objective().Value())));
            lock2 = lockMinimizeStage(*solver, stage2Terms, stage2Obj);
        } else {
            LOG(WARNING) << "ProductionGenerator: GLOP LP Stage 2 returned status "
                         << static_cast<int>(st2) << "; keeping Stage 1 optimal solution.";
        }
    }

    if (isCancelled(cancelFlag)) {
        result.status = GeneratorStatus::Cancelled;
        finalizeTiming();
        return result;
    }

    // Run Stage 3: Parsimony & tie-break
    double stage3Obj = 0.0;
    MPSolver::ResultStatus st3 = solveMinimizeStage(*solver, termsPars, stage3Obj);
    if (st3 == MPSolver::ABNORMAL && (lock1.constraint != nullptr || lock2.constraint != nullptr)) {
        lock1.relax(1e-5, 1e-9);
        lock2.relax(1e-5, 1e-9);
        st3 = solveMinimizeStage(*solver, termsPars, stage3Obj);
    }
    if (st3 == MPSolver::OPTIMAL) {
        snapshotCurrentSolution();
    } else {
        LOG(WARNING) << "ProductionGenerator: GLOP LP Stage 3 returned status "
                     << static_cast<int>(st3) << "; keeping prior stage optimal solution.";
    }

    // Strip residual simplex feasibility dust (< 1e-8 of scaled target rate) so degenerate tie-break
    // slack never spawns phantom 0-machine nodes in the synthesized graph.
    for (size_t k = 0; k < numCands; ++k) {
        if (xSol[k] <= 0.0) continue;
        double maxAmt = 1.0;
        for (const auto& [_, amt] : candidates[k].in_amounts) maxAmt = std::max(maxAmt, amt);
        for (const auto& [_, amt] : candidates[k].out_amounts) maxAmt = std::max(maxAmt, amt);
        const double scaledRate = xSol[k] / rateScale;
        if (scaledRate * maxAmt <= 1e-8 && scaledRate * candidates[k].craft_time_s <= 1e-8) {
            xSol[k] = 0.0;
        }
    }
    for (size_t c = 0; c < numConeRes; ++c) {
        if (uSol[c] / rateScale <= 1e-9) uSol[c] = 0.0;
        if (sSol[c] / rateScale <= 1e-9) sSol[c] = 0.0;
    }

    result.stats.lp_time_ms = absl::ToDoubleMilliseconds(absl::Now() - tLpStart);

    if (isCancelled(cancelFlag)) {
        result.status = GeneratorStatus::Cancelled;
        finalizeTiming();
        return result;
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
        bool pinned = false;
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
            k, nid, xSol[k], xSol[k] * cand.craft_time_s, false
        });
    }

    // 4.2 Create external ResourceSource terminals
    struct ActiveSourceInfo {
        size_t cone_slot = 0;
        uint32_t res_idx = 0;
        uint64_t node_id = static_cast<uint64_t>(-1);
        uint64_t port_id = static_cast<uint64_t>(-1);
        double lp_rate = 0.0;
        bool pinned = false;
    };
    std::vector<ActiveSourceInfo> activeSources;

    for (size_t c = 0; c < numConeRes; ++c) {
        if (uSol[c] <= kZeroEps) continue;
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

        activeSources.push_back(ActiveSourceInfo{c, resIdx, srcId, outPid, uSol[c], false});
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
        const uint64_t sinkId = previewGraph->addVirtualNode(NodeKind::ResourceSink, t.res_id);
        const Node* sinkNode = previewGraph->getNode(sinkId);
        uint64_t inPid = (sinkNode && !sinkNode->input_ports.empty())
            ? sinkNode->input_ports.front()
            : static_cast<uint64_t>(-1);

        if (inPid != static_cast<uint64_t>(-1)) {
            bool setViaExpr = false;
            if (t.spec_count == 1 && !t.single_rate_expr.empty()) {
                if (auto parsed = evaluateRateExprToCanonical(*pkg, t.res_id, t.single_rate_expr, t.single_rate_unit);
                    parsed.has_value() && std::abs(*parsed - t.rate_per_s) <= 1e-6 * std::max(1.0, t.rate_per_s)) {
                    previewGraph->setPortConstraintExpr(inPid, t.single_rate_expr, t.single_rate_unit, ConstraintMode::TARGET);
                    setViaExpr = true;
                }
            }
            if (!setViaExpr) {
                previewGraph->setPortConstraint(inPid, t.rate_per_s, ConstraintMode::TARGET);
            }
        }

        activeSinks.push_back(ActiveSinkInfo{t.res_idx, sinkId, inPid, t.rate_per_s});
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

    for (const auto& an : activeNodes) {
        const auto& cand = candidates[an.cand_idx];
        for (const auto& pe : cand.ports) {
            const Port* p = previewGraph->getPortBySlot(an.node_id, pe.slot_key);
            if (!p || !p->active) continue;
            const double rate = pe.amount_per_craft * an.lp_crafts;
            if (rate <= kZeroEps) continue;
            PortFlowBucket b{p->id, an.node_id, false, rate};
            if (pe.is_input) {
                demandByRes[pe.res_idx].push_back(b);
            } else {
                supplyByRes[pe.res_idx].push_back(b);
            }
        }
    }
    for (const auto& as : activeSources) {
        if (as.port_id != static_cast<uint64_t>(-1) && as.lp_rate > kZeroEps) {
            supplyByRes[as.res_idx].push_back(PortFlowBucket{as.port_id, as.node_id, true, as.lp_rate});
        }
    }
    for (const auto& sk : activeSinks) {
        if (sk.port_id != static_cast<uint64_t>(-1) && sk.target_rate > kZeroEps) {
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
            if (s.remaining <= kZeroEps || s.is_virtual) continue;
            for (auto& d : demands) {
                if (d.remaining <= kZeroEps || d.node_id != s.node_id) continue;
                const double flow = std::min(s.remaining, d.remaining);
                if (flow > kZeroEps) {
                    if (!previewGraph->connectionExists(s.port_id, d.port_id)) {
                        previewGraph->addConnection(s.port_id, d.port_id);
                    }
                    s.remaining -= flow;
                    d.remaining -= flow;
                }
                if (s.remaining <= kZeroEps) break;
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
                if (supplies[si].remaining <= kZeroEps) continue;
                for (size_t di = 0; di < demands.size(); ++di) {
                    if (demands[di].remaining <= kZeroEps) continue;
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
                if (supplies[si].remaining <= kZeroEps) continue;
                if (bestSi == supplies.size() ||
                    supplies[si].remaining > supplies[bestSi].remaining + 1e-12 ||
                    (std::abs(supplies[si].remaining - supplies[bestSi].remaining) <= 1e-12 &&
                     supplies[si].port_id < supplies[bestSi].port_id)) {
                    bestSi = si;
                }
            }
            size_t bestDi = demands.size();
            for (size_t di = 0; di < demands.size(); ++di) {
                if (demands[di].remaining <= kZeroEps) continue;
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
    double maxRelErr = 0.0;
    bool verified = false;

    for (size_t iter = 0; iter < kMaxWysiwygIterations; ++iter) {
        if (isCancelled(cancelFlag)) {
            result.status = GeneratorStatus::Cancelled;
            finalizeTiming();
            return result;
        }

        const auto solveRes = previewSolver->solve(*previewGraph);
        result.stats.wysiwyg_pin_iterations = iter + 1;

        maxRelErr = 0.0;
        for (const auto& an : activeNodes) {
            const Node* n = previewGraph->getNode(an.node_id);
            const double solvedM = n ? n->machine_count : 0.0;
            const double rel = std::abs(solvedM - an.lp_machines) / std::max(1.0, an.lp_machines);
            maxRelErr = std::max(maxRelErr, rel);
        }
        for (const auto& as : activeSources) {
            const Port* p = previewGraph->getPort(as.port_id);
            const double solvedR = p ? p->rate : 0.0;
            const double rel = std::abs(solvedR - as.lp_rate) / std::max(1.0, as.lp_rate);
            maxRelErr = std::max(maxRelErr, rel);
        }
        for (const auto& sk : activeSinks) {
            const Port* p = previewGraph->getPort(sk.port_id);
            const double solvedR = p ? p->rate : 0.0;
            const double rel = std::abs(solvedR - sk.target_rate) / std::max(1.0, sk.target_rate);
            maxRelErr = std::max(maxRelErr, rel);
        }

        if (solveRes.status == FactorySolver::SolverResultStatus::SUCCESS && maxRelErr <= kWysiwygRelTol) {
            verified = true;
            break;
        }

        // Apply one minimal pin to resolve parallel-branch degrees of freedom
        bool appliedPin = false;

        // Priority 1: Under-utilized ResourceSource -> switch to PUSH at lp_rate
        for (auto& as : activeSources) {
            if (as.pinned) continue;
            const Port* p = previewGraph->getPort(as.port_id);
            const double solvedR = p ? p->rate : 0.0;
            if (as.lp_rate - solvedR > kWysiwygRelTol * std::max(1.0, as.lp_rate)) {
                previewGraph->setPortConstraint(as.port_id, as.lp_rate, ConstraintMode::PUSH);
                as.pinned = true;
                ++result.stats.wysiwyg_pins_added;
                appliedPin = true;
                break;
            }
        }
        if (appliedPin) continue;

        // Priority 2: Over-utilized ResourceSource -> cap with LIMIT at lp_rate
        for (auto& as : activeSources) {
            if (as.pinned) continue;
            const Port* p = previewGraph->getPort(as.port_id);
            const double solvedR = p ? p->rate : 0.0;
            if (solvedR - as.lp_rate > kWysiwygRelTol * std::max(1.0, as.lp_rate)) {
                previewGraph->setPortConstraint(as.port_id, as.lp_rate, ConstraintMode::LIMIT);
                as.pinned = true;
                ++result.stats.wysiwyg_pins_added;
                appliedPin = true;
                break;
            }
        }
        if (appliedPin) continue;

        // Priority 3: Most over-utilized recipe node -> cap with LIMIT machine constraint
        size_t bestOverIdx = activeNodes.size();
        double bestOverRel = 0.0;
        for (size_t i = 0; i < activeNodes.size(); ++i) {
            if (activeNodes[i].pinned) continue;
            const Node* n = previewGraph->getNode(activeNodes[i].node_id);
            const double solvedM = n ? n->machine_count : 0.0;
            const double overRel = (solvedM - activeNodes[i].lp_machines) / std::max(1.0, activeNodes[i].lp_machines);
            if (overRel > kWysiwygRelTol && overRel > bestOverRel) {
                bestOverRel = overRel;
                bestOverIdx = i;
            }
        }
        if (bestOverIdx < activeNodes.size()) {
            previewGraph->setNodeMachineConstraint(
                activeNodes[bestOverIdx].node_id,
                activeNodes[bestOverIdx].lp_machines,
                ConstraintMode::LIMIT);
            activeNodes[bestOverIdx].pinned = true;
            ++result.stats.wysiwyg_pins_added;
            appliedPin = true;
            continue;
        }

        // Priority 4: Most under-utilized recipe node -> pin TARGET machine constraint
        size_t bestUnderIdx = activeNodes.size();
        double bestUnderRel = 0.0;
        for (size_t i = 0; i < activeNodes.size(); ++i) {
            if (activeNodes[i].pinned) continue;
            const Node* n = previewGraph->getNode(activeNodes[i].node_id);
            const double solvedM = n ? n->machine_count : 0.0;
            const double underRel = (activeNodes[i].lp_machines - solvedM) / std::max(1.0, activeNodes[i].lp_machines);
            if (underRel > kWysiwygRelTol && underRel > bestUnderRel) {
                bestUnderRel = underRel;
                bestUnderIdx = i;
            }
        }
        if (bestUnderIdx < activeNodes.size()) {
            previewGraph->setNodeMachineConstraint(
                activeNodes[bestUnderIdx].node_id,
                activeNodes[bestUnderIdx].lp_machines,
                ConstraintMode::TARGET);
            activeNodes[bestUnderIdx].pinned = true;
            ++result.stats.wysiwyg_pins_added;
            appliedPin = true;
            continue;
        }

        if (!appliedPin) {
            break;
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
            totalBuiltMachines += std::ceil(std::max(0.0, solvedM - 1e-9));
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
            if (!cand.is_extractor) continue;
            for (const auto& [resIdx, amt] : cand.out_amounts) {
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
        result.produced_targets.push_back(GeneratorResourceRate{
            t.res_id, t.rate_per_s, index.isNaturalRaw(t.res_idx)
        });
    }

    for (size_t c = 0; c < numConeRes; ++c) {
        if (sSol[c] <= kZeroEps) continue;
        const uint32_t resIdx = coneResources[c];
        result.excess_byproducts.push_back(GeneratorResourceRate{
            pkg->resources[resIdx].id, sSol[c], index.isNaturalRaw(resIdx)
        });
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

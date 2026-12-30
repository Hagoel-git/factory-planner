#ifndef PRODUCTION_GENERATOR_LP_INTERNAL_H
#define PRODUCTION_GENERATOR_LP_INTERNAL_H

#include "core/graph/ProductionGeneratorInternal.h"

#include <cmath>
#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "ortools/linear_solver/linear_solver.h"

namespace generator_detail {

using LpTerms = std::vector<std::pair<operations_research::MPVariable*, double>>;

struct StageLockHandle {
    operations_research::MPConstraint* constraint = nullptr;
    double objective_val = 0.0;
    double max_abs_coeff = 1.0;
    double relaxed_rel_tol = 0.0;
    std::vector<std::pair<operations_research::MPVariable*, double>> fixed_zero_vars;

    void relaxBoundOnly(double relTol, double absTol) {
        if (constraint != nullptr && max_abs_coeff > 0.0) {
            const double scaledObj = objective_val / max_abs_coeff;
            const double scaledTol = std::max(absTol, relTol * std::abs(scaledObj));
            const double newUb = scaledObj + scaledTol;
            if (newUb > constraint->ub()) {
                constraint->SetUB(newUb);
            }
        }
        relaxed_rel_tol = std::max(relaxed_rel_tol, relTol);
    }

    void unfixZeroVars() const {
        for (const auto& [var, prevUb] : fixed_zero_vars) {
            if (var != nullptr && var->ub() < prevUb) {
                var->SetUB(prevUb);
            }
        }
    }

    void relax(double relTol, double absTol) {
        relaxBoundOnly(relTol, absTol);
        unfixZeroVars();
    }
};

inline double cleanScaledVal(const operations_research::MPVariable* var) {
    if (!var) return 0.0;
    const double scaled = var->solution_value();
    if (!std::isfinite(scaled) || std::abs(scaled) <= kScaledZeroEps) {
        return 0.0;
    }
    return std::max(0.0, scaled);
}

// Implemented out-of-line in ProductionGeneratorLp.cpp (keeps thread_local state unique).
std::unique_ptr<operations_research::MPSolver> createGlopSolver(const char* name);

operations_research::MPSolver::ResultStatus solveGlopWithRetry(
    operations_research::MPSolver& solver,
    bool allowFeasTolRelaxOnInfeasible = false,
    bool allowRetryOnSpuriousUnbounded = false,
    int64_t maxTotalMs = 0,
    bool forceFreshBasis = false,
    bool* outUsedRelaxedFeasTol = nullptr,
    GlopRetryHint* retryHint = nullptr);

operations_research::MPSolver::ResultStatus solveMinimizeStage(
    operations_research::MPSolver& solver,
    const LpTerms& terms,
    double& outObjectiveVal,
    double* outMaxAbsCoeff = nullptr,
    bool allowFeasTolRelaxOnInfeasible = false,
    int64_t maxTotalMs = 0,
    bool forceFreshBasis = false,
    bool* outUsedRelaxedFeasTol = nullptr,
    GlopRetryHint* retryHint = nullptr);

LpTerms bindLinearCost(
    const LinearCost& cost,
    const std::vector<operations_research::MPVariable*>& xVars,
    const std::vector<operations_research::MPVariable*>& uVars,
    const std::vector<operations_research::MPVariable*>& sVars);

std::vector<operations_research::MPVariable*> collectZeroVariablesByReducedCost(
    const std::vector<operations_research::MPVariable*>& xVars,
    const std::vector<operations_research::MPVariable*>& uVars,
    const std::vector<operations_research::MPVariable*>& sVars,
    double objScale,
    double relTol = 1e-9);

std::vector<std::pair<operations_research::MPVariable*, double>> applyZeroVariableFixes(
    const std::vector<operations_research::MPVariable*>& zeroVars);

StageLockHandle lockMinimizeStage(
    operations_research::MPSolver& solver,
    const LpTerms& terms,
    double objectiveVal,
    double relTol = 1e-8,
    double absTol = 1e-11);

} // namespace generator_detail

#endif // PRODUCTION_GENERATOR_LP_INTERNAL_H
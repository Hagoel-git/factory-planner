#ifndef EXPREVALUATOR_H
#define EXPREVALUATOR_H

#include "core/expr/ExprAst.h"
#include "core/expr/ExprEnv.h"
#include "core/expr/ExprValue.h"

#include <cstdint>
#include <string>
#include <unordered_map>

namespace expr {

// Evaluates a compiled expression against the provided runtime environment (§5.7–§5.8).
// Never throws exceptions; runtime errors are returned via EvalResult::ok == false.
EvalResult evaluate(const CompiledExpr& expr, const EvalEnv& env);

// Zero-allocation scalar/indexed evaluation fast path.
// On success returns true and populates `outVal` (pointing into `boxedOut` if kind == BoxedPtr).
// On failure returns false and writes the error message into `errOut`.
bool evaluateFast(
    const CompiledExpr& expr,
    const EvalEnv& env,
    FastVal& outVal,
    EvalValue& boxedOut,
    std::string& errOut);

// Materializes a FastVal into an owning EvalValue using `packIndex` when needed.
EvalValue fastValToEvalValue(const FastVal& v, const PackEvalIndex* packIndex);

// Populates AstNode::slot_index / sub_index immutably against a built PackEvalIndex.
// Safe to call once during pack loading (Stage 9) before sharing GamePackage across threads.
void bindAstSlots(
    CompiledExpr& expr,
    const PackEvalIndex& packIndex,
    const std::unordered_map<std::string, int32_t>* letIndexMap = nullptr);

} // namespace expr

#endif // EXPREVALUATOR_H

#include "core/data/RecipeSearchIndex.h"

#include "common/NumberFormat.h"
#include "common/StringUtils.h"
#include "core/expr/ExprEvaluator.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <functional>
#include <iterator>
#include <limits>
#include <memory>
#include <thread>

namespace gamedata {

namespace {

const std::vector<uint32_t> kEmptyIndexList;
const std::string kEmptyString;
const std::vector<EvaluatedRecipeRowMeta> kEmptyRowMeta;
const std::vector<EvaluatedPort> kEmptyEvaluatedPorts;

void appendAsciiLower(std::string& dst, std::string_view text) {
    const size_t base = dst.size();
    dst.resize(base + text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        dst[base + i] = static_cast<char>(
            std::tolower(static_cast<unsigned char>(text[i])));
    }
}

void pushUniqueSorted(std::vector<uint32_t>& vec, uint32_t idx) {
    if (vec.empty() || vec.back() != idx) {
        vec.push_back(idx);
    }
}

RecipeSearchField scopeToField(RecipeSearchScope scope) {
    switch (scope) {
        case RecipeSearchScope::Any:     return RecipeSearchField::Any;
        case RecipeSearchScope::Input:   return RecipeSearchField::Input;
        case RecipeSearchScope::Output:  return RecipeSearchField::Output;
        case RecipeSearchScope::Machine: return RecipeSearchField::Machine;
    }
    return RecipeSearchField::Any;
}

char fieldTag(RecipeSearchField field) {
    switch (field) {
        case RecipeSearchField::Any:      return 'a';
        case RecipeSearchField::Name:     return 'n';
        case RecipeSearchField::Input:    return 'i';
        case RecipeSearchField::Output:   return 'o';
        case RecipeSearchField::Machine:  return 'm';
        case RecipeSearchField::Category: return 'c';
        case RecipeSearchField::Setup:    return 's';
    }
    return 'a';
}

int fieldSelectivityRank(RecipeSearchField field) {
    switch (field) {
        case RecipeSearchField::Category: return 0;
        case RecipeSearchField::Setup:    return 1;
        case RecipeSearchField::Machine:  return 2;
        case RecipeSearchField::Name:     return 3;
        case RecipeSearchField::Input:    return 4;
        case RecipeSearchField::Output:   return 5;
        case RecipeSearchField::Any:      return 6;
    }
    return 6;
}

std::optional<RecipeSearchField> parseFieldPrefix(std::string_view prefixLower) {
    if (prefixLower == "in") return RecipeSearchField::Input;
    if (prefixLower == "out") return RecipeSearchField::Output;
    if (prefixLower == "m" || prefixLower == "machine") return RecipeSearchField::Machine;
    if (prefixLower == "cat" || prefixLower == "category") return RecipeSearchField::Category;
    if (prefixLower == "setup") return RecipeSearchField::Setup;
    if (prefixLower == "name") return RecipeSearchField::Name;
    return std::nullopt;
}

bool isQueryStrictNarrowing(const ParsedRecipeQuery& prev, const ParsedRecipeQuery& next) {
    if (prev.tokens.empty() || next.tokens.empty()) {
        return false;
    }
    for (const auto& oldTok : prev.tokens) {
        bool covered = false;
        for (const auto& newTok : next.tokens) {
            const bool fieldCompatible =
                (oldTok.field == newTok.field) ||
                (oldTok.field == RecipeSearchField::Any);
            if (fieldCompatible && newTok.text.find(oldTok.text) != std::string::npos) {
                covered = true;
                break;
            }
        }
        if (!covered) {
            return false;
        }
    }
    return true;
}

bool hasFailedReferencedGlobal(
    const expr::CompiledExpr& compiled,
    const ResolvedGlobals& globals) {
    for (const std::string& gid : compiled.referenced_globals) {
        auto it = globals.status_by_global.find(gid);
        if (it != globals.status_by_global.end() &&
            (it->second == EvalStatus::ERROR || it->second == EvalStatus::BLOCKED)) {
            return true;
        }
    }
    return false;
}

const ResolvedGlobals& resolveEffectiveGlobalsRef(
    const GamePackage& pkg,
    const ResolvedGlobals* globals,
    ResolvedGlobals& fallbackStorage) {
    if (globals != nullptr) {
        const bool empty =
            globals->eval_values.empty() &&
            globals->status_by_global.empty() &&
            globals->visible.empty() &&
            globals->param_ui.empty() &&
            globals->resolved_values.empty() &&
            globals->messages_by_global.empty();
        if (!empty || pkg.globals.empty()) {
            return *globals;
        }
    }
    if (!pkg.globals.empty()) {
        fallbackStorage = resolveProjectGlobals(pkg, {});
    }
    return fallbackStorage;
}

bool astReferencesRecipe(const expr::AstNode* node) {
    if (node == nullptr) {
        return false;
    }
    switch (node->access_kind) {
        case expr::ResolvedAccessKind::RecipeId:
        case expr::ResolvedAccessKind::RecipeTime:
        case expr::ResolvedAccessKind::RecipeTimeRaw:
        case expr::ResolvedAccessKind::RecipeInputItemsTotal:
        case expr::ResolvedAccessKind::RecipeInputFluidsTotal:
        case expr::ResolvedAccessKind::RecipeOutputItemsTotal:
        case expr::ResolvedAccessKind::RecipeOutputFluidsTotal:
        case expr::ResolvedAccessKind::RecipeAttr:
            return true;
        default:
            break;
    }
    if (astReferencesRecipe(node->left.get()) || astReferencesRecipe(node->right.get())) {
        return true;
    }
    for (const auto& arg : node->args) {
        if (astReferencesRecipe(arg.get())) {
            return true;
        }
    }
    return false;
}

bool astReferencesRecipeId(const expr::AstNode* node) {
    if (node == nullptr) {
        return false;
    }
    if (node->access_kind == expr::ResolvedAccessKind::RecipeId) {
        return true;
    }
    if (astReferencesRecipeId(node->left.get()) || astReferencesRecipeId(node->right.get())) {
        return true;
    }
    for (const auto& arg : node->args) {
        if (astReferencesRecipeId(arg.get())) {
            return true;
        }
    }
    return false;
}

expr::EvalResult evalRecipeInvariantSubtree(const expr::AstNode& sub, const expr::EvalEnv& constEnv) {
    expr::CompiledExpr tmp;
    tmp.root = std::make_unique<expr::AstNode>(sub);
    tmp.type = sub.resolved_type;
    return expr::evaluate(tmp, constEnv);
}

// ============================================================================
// Fast-Path AST Evaluators for `recipe.*` / `recipe.attrs` (zero per-recipe EvalEnv)
// ============================================================================

struct FastNumberExtractor {
    enum class Kind {
        Constant,
        RecipeTime,
        RecipeTimeRaw,
        InputItemsTotal,
        InputFluidsTotal,
        OutputItemsTotal,
        OutputFluidsTotal,
        RecipeAttr
    };

    Kind kind = Kind::Constant;
    double const_val = 0.0;
    std::string attr_name;
    double default_val = 0.0;

    bool eval(const Recipe& r, double& outVal) const {
        double v = 0.0;
        switch (kind) {
            case Kind::Constant:          v = const_val; break;
            case Kind::RecipeTime:        v = r.time_seconds; break;
            case Kind::RecipeTimeRaw:     v = r.time_raw; break;
            case Kind::InputItemsTotal:   v = r.input_items_total; break;
            case Kind::InputFluidsTotal:  v = r.input_fluids_total; break;
            case Kind::OutputItemsTotal:  v = r.output_items_total; break;
            case Kind::OutputFluidsTotal: v = r.output_fluids_total; break;
            case Kind::RecipeAttr: {
                auto it = r.attrs.find(attr_name);
                if (it != r.attrs.end() && it->second.isNumber()) {
                    v = it->second.asNumber();
                } else {
                    v = default_val;
                }
                break;
            }
        }
        if (!std::isfinite(v)) {
            return false;
        }
        outVal = expr::normalizeZero(v);
        return true;
    }
};

std::optional<FastNumberExtractor> tryBuildFastNumberExtractor(
    const expr::AstNode* node,
    const GamePackage& pkg,
    const expr::EvalEnv& constEnv) {
    if (node == nullptr || node->resolved_type.kind != expr::ValueKind::Number) {
        return std::nullopt;
    }
    if (!astReferencesRecipe(node)) {
        expr::EvalResult res = evalRecipeInvariantSubtree(*node, constEnv);
        if (!res.ok || !res.value.isNumber() || !std::isfinite(res.value.asNumber())) {
            return std::nullopt;
        }
        FastNumberExtractor ext;
        ext.kind = FastNumberExtractor::Kind::Constant;
        ext.const_val = expr::normalizeZero(res.value.asNumber());
        return ext;
    }
    if (node->kind != expr::AstKind::Member) {
        return std::nullopt;
    }
    FastNumberExtractor ext;
    switch (node->access_kind) {
        case expr::ResolvedAccessKind::RecipeTime:
            ext.kind = FastNumberExtractor::Kind::RecipeTime;
            return ext;
        case expr::ResolvedAccessKind::RecipeTimeRaw:
            ext.kind = FastNumberExtractor::Kind::RecipeTimeRaw;
            return ext;
        case expr::ResolvedAccessKind::RecipeInputItemsTotal:
            ext.kind = FastNumberExtractor::Kind::InputItemsTotal;
            return ext;
        case expr::ResolvedAccessKind::RecipeInputFluidsTotal:
            ext.kind = FastNumberExtractor::Kind::InputFluidsTotal;
            return ext;
        case expr::ResolvedAccessKind::RecipeOutputItemsTotal:
            ext.kind = FastNumberExtractor::Kind::OutputItemsTotal;
            return ext;
        case expr::ResolvedAccessKind::RecipeOutputFluidsTotal:
            ext.kind = FastNumberExtractor::Kind::OutputFluidsTotal;
            return ext;
        case expr::ResolvedAccessKind::RecipeAttr: {
            ext.kind = FastNumberExtractor::Kind::RecipeAttr;
            ext.attr_name = node->resolved_key;
            ext.default_val = 0.0;
            if (auto it = pkg.base_eval_env.recipe_attr_defaults.find(ext.attr_name);
                it != pkg.base_eval_env.recipe_attr_defaults.end() && it->second.isNumber()) {
                ext.default_val = it->second.asNumber();
            }
            return ext;
        }
        default:
            return std::nullopt;
    }
}

struct FastStringExtractor {
    enum class Kind {
        Constant,
        RecipeId,
        RecipeAttr
    };

    Kind kind = Kind::Constant;
    std::string const_val;
    std::string attr_name;
    std::string default_val;

    std::string_view eval(const Recipe& r) const {
        switch (kind) {
            case Kind::Constant: return const_val;
            case Kind::RecipeId: return r.id;
            case Kind::RecipeAttr: {
                auto it = r.attrs.find(attr_name);
                if (it != r.attrs.end() && it->second.isString()) {
                    return it->second.asString();
                }
                return default_val;
            }
        }
        return {};
    }
};

std::optional<FastStringExtractor> tryBuildFastStringExtractor(
    const expr::AstNode* node,
    const GamePackage& pkg,
    const expr::EvalEnv& constEnv) {
    if (node == nullptr || node->resolved_type.kind != expr::ValueKind::String) {
        return std::nullopt;
    }
    if (!astReferencesRecipe(node)) {
        expr::EvalResult res = evalRecipeInvariantSubtree(*node, constEnv);
        if (!res.ok || !res.value.isString()) {
            return std::nullopt;
        }
        FastStringExtractor ext;
        ext.kind = FastStringExtractor::Kind::Constant;
        ext.const_val = res.value.asString();
        return ext;
    }
    if (node->kind != expr::AstKind::Member) {
        return std::nullopt;
    }
    FastStringExtractor ext;
    if (node->access_kind == expr::ResolvedAccessKind::RecipeId) {
        ext.kind = FastStringExtractor::Kind::RecipeId;
        return ext;
    }
    if (node->access_kind == expr::ResolvedAccessKind::RecipeAttr) {
        ext.kind = FastStringExtractor::Kind::RecipeAttr;
        ext.attr_name = node->resolved_key;
        if (auto it = pkg.base_eval_env.recipe_attr_defaults.find(ext.attr_name);
            it != pkg.base_eval_env.recipe_attr_defaults.end() && it->second.isString()) {
            ext.default_val = it->second.asString();
        }
        return ext;
    }
    return std::nullopt;
}

using FastBoolPredicate = std::function<bool(const Recipe&)>;

std::optional<FastBoolPredicate> tryBuildFastBoolPredicate(
    const expr::AstNode* node,
    const GamePackage& pkg,
    const expr::EvalEnv& constEnv) {
    if (node == nullptr || node->resolved_type.kind != expr::ValueKind::Bool) {
        return std::nullopt;
    }
    if (!astReferencesRecipe(node)) {
        expr::EvalResult res = evalRecipeInvariantSubtree(*node, constEnv);
        if (!res.ok || !res.value.isBool()) {
            return std::nullopt;
        }
        const bool val = res.value.asBool();
        return FastBoolPredicate([val](const Recipe&) { return val; });
    }
    if (node->kind == expr::AstKind::Member &&
        node->access_kind == expr::ResolvedAccessKind::RecipeAttr) {
        std::string attrName = node->resolved_key;
        bool defVal = false;
        if (auto it = pkg.base_eval_env.recipe_attr_defaults.find(attrName);
            it != pkg.base_eval_env.recipe_attr_defaults.end() && it->second.isBool()) {
            defVal = it->second.asBool();
        }
        return FastBoolPredicate([attrName = std::move(attrName), defVal](const Recipe& r) {
            auto it = r.attrs.find(attrName);
            if (it != r.attrs.end() && it->second.isBool()) {
                return it->second.asBool();
            }
            return defVal;
        });
    }
    if (node->kind == expr::AstKind::UnaryOp && node->unary_op == expr::UnaryOpKind::Not) {
        auto sub = tryBuildFastBoolPredicate(node->left.get(), pkg, constEnv);
        if (!sub.has_value()) {
            return std::nullopt;
        }
        return FastBoolPredicate([pred = std::move(*sub)](const Recipe& r) { return !pred(r); });
    }
    if (node->kind == expr::AstKind::BinaryOp) {
        const expr::BinaryOpKind op = node->binary_op;
        if (op == expr::BinaryOpKind::And || op == expr::BinaryOpKind::Or) {
            auto lhs = tryBuildFastBoolPredicate(node->left.get(), pkg, constEnv);
            auto rhs = tryBuildFastBoolPredicate(node->right.get(), pkg, constEnv);
            if (!lhs.has_value() || !rhs.has_value()) {
                return std::nullopt;
            }
            if (op == expr::BinaryOpKind::And) {
                return FastBoolPredicate([l = std::move(*lhs), rPred = std::move(*rhs)](const Recipe& r) {
                    return l(r) && rPred(r);
                });
            }
            return FastBoolPredicate([l = std::move(*lhs), rPred = std::move(*rhs)](const Recipe& r) {
                return l(r) || rPred(r);
            });
        }
        if (op == expr::BinaryOpKind::Lt || op == expr::BinaryOpKind::Le ||
            op == expr::BinaryOpKind::Gt || op == expr::BinaryOpKind::Ge ||
            op == expr::BinaryOpKind::Eq || op == expr::BinaryOpKind::Ne) {
            if (node->left && node->right &&
                node->left->resolved_type.kind == expr::ValueKind::Number &&
                node->right->resolved_type.kind == expr::ValueKind::Number) {
                auto lhs = tryBuildFastNumberExtractor(node->left.get(), pkg, constEnv);
                auto rhs = tryBuildFastNumberExtractor(node->right.get(), pkg, constEnv);
                if (!lhs.has_value() || !rhs.has_value()) {
                    return std::nullopt;
                }
                return FastBoolPredicate([l = std::move(*lhs), rExt = std::move(*rhs), op](const Recipe& r) {
                    double lv = 0.0;
                    double rv = 0.0;
                    if (!l.eval(r, lv) || !rExt.eval(r, rv)) {
                        return false;
                    }
                    switch (op) {
                        case expr::BinaryOpKind::Lt: return lv < rv;
                        case expr::BinaryOpKind::Le: return lv <= rv;
                        case expr::BinaryOpKind::Gt: return lv > rv;
                        case expr::BinaryOpKind::Ge: return lv >= rv;
                        case expr::BinaryOpKind::Eq: return lv == rv;
                        case expr::BinaryOpKind::Ne: return lv != rv;
                        default: return false;
                    }
                });
            }
            if ((op == expr::BinaryOpKind::Eq || op == expr::BinaryOpKind::Ne) &&
                node->left && node->right &&
                node->left->resolved_type.kind == expr::ValueKind::Bool &&
                node->right->resolved_type.kind == expr::ValueKind::Bool) {
                auto lhs = tryBuildFastBoolPredicate(node->left.get(), pkg, constEnv);
                auto rhs = tryBuildFastBoolPredicate(node->right.get(), pkg, constEnv);
                if (!lhs.has_value() || !rhs.has_value()) {
                    return std::nullopt;
                }
                return FastBoolPredicate([l = std::move(*lhs), rPred = std::move(*rhs), op](const Recipe& r) {
                    return (op == expr::BinaryOpKind::Eq) ? (l(r) == rPred(r)) : (l(r) != rPred(r));
                });
            }
            if ((op == expr::BinaryOpKind::Eq || op == expr::BinaryOpKind::Ne) &&
                node->left && node->right &&
                node->left->resolved_type.kind == expr::ValueKind::String &&
                node->right->resolved_type.kind == expr::ValueKind::String) {
                auto lhs = tryBuildFastStringExtractor(node->left.get(), pkg, constEnv);
                auto rhs = tryBuildFastStringExtractor(node->right.get(), pkg, constEnv);
                if (!lhs.has_value() || !rhs.has_value()) {
                    return std::nullopt;
                }
                return FastBoolPredicate([l = std::move(*lhs), rExt = std::move(*rhs), op](const Recipe& r) {
                    return (op == expr::BinaryOpKind::Eq) ? (l.eval(r) == rExt.eval(r)) : (l.eval(r) != rExt.eval(r));
                });
            }
        }
    }
    return std::nullopt;
}

void evaluateBatchBoolExpr(
    const GamePackage& pkg,
    const expr::CompiledExpr& compiled,
    const ResolvedGlobals& globals,
    const std::optional<expr::EvalValue>& optionVal,
    bool globalFailValue,
    std::vector<uint8_t>& outMask,
    RecipeSearchStats& stats) {
    const size_t n = pkg.recipes.size();
    outMask.assign(n, 0);
    if (!compiled.isValid()) {
        if (globalFailValue) {
            std::fill(outMask.begin(), outMask.end(), 1);
        }
        return;
    }
    if (hasFailedReferencedGlobal(compiled, globals)) {
        if (globalFailValue) {
            std::fill(outMask.begin(), outMask.end(), 1);
        }
        return;
    }

    expr::EvalEnv env = expr::EvalEnv::withBase(pkg.base_eval_env);
    env.globals = globals.eval_values;
    env.option_value = optionVal;

    if (auto fastPred = tryBuildFastBoolPredicate(compiled.root.get(), pkg, env)) {
        ++stats.fast_path_runs;
        for (size_t i = 0; i < n; ++i) {
            outMask[i] = (*fastPred)(pkg.recipes[i]) ? 1 : 0;
        }
        return;
    }

    ++stats.fallback_eval_runs;
    const bool needsId = astReferencesRecipeId(compiled.root.get());
    for (size_t i = 0; i < n; ++i) {
        const Recipe& r = pkg.recipes[i];
        if (needsId) {
            env.recipe.id = r.id;
        }
        env.recipe.time = r.time_seconds;
        env.recipe.time_raw = r.time_raw;
        env.recipe.input_items_total = r.input_items_total;
        env.recipe.input_fluids_total = r.input_fluids_total;
        env.recipe.output_items_total = r.output_items_total;
        env.recipe.output_fluids_total = r.output_fluids_total;
        env.recipe.attrs_ptr = &r.attrs;
        expr::EvalResult res = expr::evaluate(compiled, env);
        outMask[i] = (res.ok && res.value.isBool() && res.value.asBool()) ? 1 : 0;
    }
}

void evaluateBatchNumberExpr(
    const GamePackage& pkg,
    const expr::CompiledExpr& compiled,
    const ResolvedGlobals& globals,
    std::vector<double>& outValues,
    RecipeSearchStats& stats) {
    const size_t n = pkg.recipes.size();
    const double kNaN = std::numeric_limits<double>::quiet_NaN();
    outValues.assign(n, kNaN);
    if (!compiled.isValid() || hasFailedReferencedGlobal(compiled, globals)) {
        return;
    }

    expr::EvalEnv env = expr::EvalEnv::withBase(pkg.base_eval_env);
    env.globals = globals.eval_values;

    if (auto fastNum = tryBuildFastNumberExtractor(compiled.root.get(), pkg, env)) {
        ++stats.fast_path_runs;
        for (size_t i = 0; i < n; ++i) {
            double v = 0.0;
            if (fastNum->eval(pkg.recipes[i], v)) {
                outValues[i] = v;
            }
        }
        return;
    }

    ++stats.fallback_eval_runs;
    const bool needsId = astReferencesRecipeId(compiled.root.get());
    for (size_t i = 0; i < n; ++i) {
        const Recipe& r = pkg.recipes[i];
        if (needsId) {
            env.recipe.id = r.id;
        }
        env.recipe.time = r.time_seconds;
        env.recipe.time_raw = r.time_raw;
        env.recipe.input_items_total = r.input_items_total;
        env.recipe.input_fluids_total = r.input_fluids_total;
        env.recipe.output_items_total = r.output_items_total;
        env.recipe.output_fluids_total = r.output_fluids_total;
        env.recipe.attrs_ptr = &r.attrs;
        expr::EvalResult res = expr::evaluate(compiled, env);
        if (res.ok && res.value.isNumber() && std::isfinite(res.value.asNumber())) {
            outValues[i] = expr::normalizeZero(res.value.asNumber());
        }
    }
}

uint32_t computeRelevanceTier(
    const RecipeSearchIndex& index,
    uint32_t recipeIdx,
    const ParsedRecipeQuery& query) {
    const std::string_view nameOnly = index.nameOnlyField(recipeIdx);
    const std::string_view outField = index.outputField(recipeIdx);
    const std::string_view inField = index.inputField(recipeIdx);

    bool hasUnprefixed = false;
    bool allInName = true;
    bool allInOut = true;
    bool allInIn = true;
    bool anyInNameOrOut = false;
    std::string_view firstUnprefixed;
    size_t unprefixedCount = 0;

    for (const auto& tok : query.tokens) {
        if (tok.explicit_prefix) {
            continue;
        }
        hasUnprefixed = true;
        if (unprefixedCount == 0) {
            firstUnprefixed = tok.text;
        }
        ++unprefixedCount;
        const bool inName = nameOnly.find(tok.text) != std::string_view::npos;
        const bool inOut = outField.find(tok.text) != std::string_view::npos;
        const bool inIn = inField.find(tok.text) != std::string_view::npos;
        allInName = allInName && inName;
        allInOut = allInOut && inOut;
        allInIn = allInIn && inIn;
        anyInNameOrOut = anyInNameOrOut || inName || inOut;
    }

    if (!hasUnprefixed) {
        return 5;
    }
    if (unprefixedCount == 1) {
        if (nameOnly == firstUnprefixed) {
            return 0;
        }
        if (nameOnly.size() >= firstUnprefixed.size() &&
            nameOnly.substr(0, firstUnprefixed.size()) == firstUnprefixed) {
            return 1;
        }
    }
    if (allInName) {
        if (!firstUnprefixed.empty() &&
            nameOnly.size() >= firstUnprefixed.size() &&
            nameOnly.substr(0, firstUnprefixed.size()) == firstUnprefixed) {
            return 1;
        }
        return 2;
    }
    if (allInOut) {
        return 3;
    }
    if (allInIn) {
        return 4;
    }
    if (anyInNameOrOut) {
        return 5;
    }
    return 6;
}

} // namespace

// ============================================================================
// Pure Headless Query, Formatting & Navigation Helpers
// ============================================================================

ParsedRecipeQuery parseRecipeQuery(std::string_view rawQuery, RecipeSearchScope quickScope) {
    ParsedRecipeQuery parsed;
    const RecipeSearchField defaultField = scopeToField(quickScope);

    const size_t len = rawQuery.size();
    size_t pos = 0;

    while (pos < len) {
        while (pos < len && std::isspace(static_cast<unsigned char>(rawQuery[pos]))) {
            ++pos;
        }
        if (pos >= len) {
            break;
        }

        RecipeSearchField field = defaultField;
        bool explicitPrefix = false;
        std::string value;

        if (rawQuery[pos] == '"') {
            // Standalone quoted phrase
            ++pos;
            const size_t start = pos;
            while (pos < len && rawQuery[pos] != '"') {
                ++pos;
            }
            value = RecipeSearchIndex::toAsciiLower(rawQuery.substr(start, pos - start));
            if (pos < len && rawQuery[pos] == '"') {
                ++pos;
            }
        } else {
            // Scan until whitespace or opening quote after a colon
            const size_t tokStart = pos;
            size_t colonPos = std::string_view::npos;
            while (pos < len && !std::isspace(static_cast<unsigned char>(rawQuery[pos]))) {
                if (rawQuery[pos] == ':' && colonPos == std::string_view::npos) {
                    colonPos = pos;
                    if (pos + 1 < len && rawQuery[pos + 1] == '"') {
                        ++pos; // Advance to '"' and break out to read quoted value
                        break;
                    }
                }
                ++pos;
            }

            if (colonPos != std::string_view::npos) {
                const std::string prefixLower =
                    RecipeSearchIndex::toAsciiLower(rawQuery.substr(tokStart, colonPos - tokStart));
                if (auto parsedField = parseFieldPrefix(prefixLower)) {
                    field = *parsedField;
                    explicitPrefix = true;
                    if (pos < len && rawQuery[pos] == '"') {
                        ++pos; // Skip opening quote
                        const size_t qStart = pos;
                        while (pos < len && rawQuery[pos] != '"') {
                            ++pos;
                        }
                        value = RecipeSearchIndex::toAsciiLower(rawQuery.substr(qStart, pos - qStart));
                        if (pos < len && rawQuery[pos] == '"') {
                            ++pos;
                        }
                    } else {
                        value = RecipeSearchIndex::toAsciiLower(
                            rawQuery.substr(colonPos + 1, pos - (colonPos + 1)));
                    }
                } else {
                    // Unrecognized prefix (e.g. "mk:2"): keep whole token unprefixed
                    if (pos < len && rawQuery[pos] == '"') {
                        // Consume through closing quote as part of raw token
                        while (pos < len && !std::isspace(static_cast<unsigned char>(rawQuery[pos]))) {
                            ++pos;
                        }
                    }
                    value = RecipeSearchIndex::toAsciiLower(rawQuery.substr(tokStart, pos - tokStart));
                }
            } else {
                value = RecipeSearchIndex::toAsciiLower(rawQuery.substr(tokStart, pos - tokStart));
            }
        }

        if (!value.empty() && value.find('\0') == std::string::npos) {
            parsed.tokens.push_back(RecipeSearchToken{field, std::move(value), explicitPrefix});
        }
    }

    if (!parsed.tokens.empty()) {
        // Order tokens most-selective first for fastest short-circuit rejection on 50k scans
        // while keeping deterministic canonical serialization.
        std::stable_sort(parsed.tokens.begin(), parsed.tokens.end(),
                         [](const RecipeSearchToken& a, const RecipeSearchToken& b) {
                             return fieldSelectivityRank(a.field) < fieldSelectivityRank(b.field);
                         });
        for (size_t i = 0; i < parsed.tokens.size(); ++i) {
            if (i > 0) parsed.normalized.push_back(' ');
            parsed.normalized.push_back(fieldTag(parsed.tokens[i].field));
            parsed.normalized.push_back(':');
            parsed.normalized.append(parsed.tokens[i].text);
        }
    }

    return parsed;
}

std::string formatRecipePortAmount(const GamePackage& pkg, const RecipePort& port) {
    const std::string resId = port.res.value_or("");
    const double scale = resId.empty() ? 1.0 : pkg.resourceDisplayScale(resId);
    const std::string unit = resId.empty() ? std::string{} : pkg.resourceDisplayUnit(resId);
    const double displayAmount = port.amount * scale;
    std::string numStr = numfmt::formatNumber(displayAmount, numfmt::DisplayPrecision::Auto);
    if (unit.empty()) {
        return numStr;
    }
    if (unit.size() == 1 || unit.front() == '/') {
        return numStr + unit;
    }
    return numStr + " " + unit;
}

std::string formatRecipeCraftTime(const GamePackage& pkg, const Recipe& recipe) {
    const std::string secStr = numfmt::formatNumber(recipe.time_seconds, numfmt::DisplayPrecision::Auto) + "s";
    if (pkg.units.recipe_time == RecipeTimeUnit::Ticks) {
        const std::string tickStr = numfmt::formatNumber(recipe.time_raw, numfmt::DisplayPrecision::Auto) + "t";
        return secStr + " (" + tickStr + ")";
    }
    return secStr;
}

double computeContextResourceQuantity(
    const Recipe& recipe,
    RecipeSearchContextKind contextKind,
    std::string_view resourceId) {
    if (contextKind == RecipeSearchContextKind::All || resourceId.empty()) {
        return 0.0;
    }
    const auto& ports = (contextKind == RecipeSearchContextKind::ProducingResource)
        ? recipe.out
        : recipe.in;
    double total = 0.0;
    for (const auto& port : ports) {
        if (!port.res.has_value() || *port.res != resourceId) {
            continue;
        }
        if (std::isfinite(port.amount) && std::isfinite(port.chance)) {
            const double contrib = port.amount * port.chance;
            if (contrib > 0.0) {
                total += contrib;
            }
        }
    }
    return expr::normalizeZero(total);
}

int stepRecipePickerHighlight(int currentRow, int rowCount, int delta) {
    if (rowCount <= 0) {
        return 0;
    }
    int next = currentRow + delta;
    if (next < 0) next = 0;
    if (next >= rowCount) next = rowCount - 1;
    return next;
}

// ============================================================================
// RecipeSearchIndex
// ============================================================================

std::string RecipeSearchIndex::toAsciiLower(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    appendAsciiLower(out, text);
    return out;
}

RecipeSearchIndex RecipeSearchIndex::build(
    const GamePackage& pkg,
    const std::atomic<bool>* cancelFlag,
    const std::function<void(float)>& progressCb) {
    auto isCancelled = [&]() -> bool {
        return cancelFlag != nullptr && cancelFlag->load(std::memory_order_relaxed);
    };

    RecipeSearchIndex index;
    if (isCancelled()) {
        return index;
    }

    const size_t numRecipes = pkg.recipes.size();
    const size_t numMachines = pkg.machines.size();

    index.m_byMachine.resize(numMachines);
    index.m_machineIndex.reserve(numMachines);
    std::vector<std::string> lowerMachineNames(numMachines);
    std::vector<std::string> lowerMachineIds(numMachines);
    for (size_t i = 0; i < numMachines; ++i) {
        index.m_machineIndex[pkg.machines[i].id] = static_cast<uint32_t>(i);
        lowerMachineNames[i] = toAsciiLower(pkg.machines[i].name);
        lowerMachineIds[i] = toAsciiLower(pkg.machines[i].id);
    }

    // Precompute static extra_ports metadata (O(profiles + machines)).
    index.m_machineHasExtraPorts.assign(numMachines, 0);
    for (const Profile& prof : pkg.profiles) {
        if (prof.extra_ports.empty()) {
            continue;
        }
        index.m_hasAnyExtraPorts = true;
        for (const auto& ep : prof.extra_ports) {
            if (ep.resource.has_value() && !ep.resource->empty()) {
                index.m_staticExtraPortResources.insert(*ep.resource);
            } else if (ep.resource_param.has_value() || ep.resource_expr.has_value()) {
                index.m_hasDynamicExtraPortResource = true;
            }
        }
    }
    if (index.m_hasAnyExtraPorts) {
        for (size_t i = 0; i < numMachines; ++i) {
            if (const Profile* prof = pkg.findProfile(pkg.machines[i].profile);
                prof != nullptr && !prof->extra_ports.empty()) {
                index.m_machineHasExtraPorts[i] = 1;
            }
        }
    }

    if (numRecipes == 0) {
        index.m_recipeMachineOffsets.push_back(0);
        if (progressCb) {
            progressCb(1.0f);
        }
        return index;
    }

    if (isCancelled()) {
        return RecipeSearchIndex{};
    }

    // Pre-lowercase all resource display names & IDs once to avoid repeated conversions over 50k+ recipes.
    std::vector<std::string> lowerResourceNames(pkg.resources.size());
    std::vector<std::string> lowerResourceIds(pkg.resources.size());
    for (size_t i = 0; i < pkg.resources.size(); ++i) {
        lowerResourceNames[i] = toAsciiLower(pkg.resources[i].name);
        lowerResourceIds[i] = toAsciiLower(pkg.resources[i].id);
    }

    if (index.m_hasAnyExtraPorts && !index.m_staticExtraPortResources.empty()) {
        index.m_staticExtraPortMeta.reserve(index.m_staticExtraPortResources.size());
        for (const std::string& resId : index.m_staticExtraPortResources) {
            RecipeSearchIndex::StaticExtraPortResourceMeta meta;
            meta.resource_id = resId;
            if (auto rit = pkg.resource_index.find(resId); rit != pkg.resource_index.end()) {
                meta.lower_name = lowerResourceNames[rit->second];
                meta.lower_id = lowerResourceIds[rit->second];
                index.m_staticExtraPortHaystack.append(meta.lower_name);
                index.m_staticExtraPortHaystack.push_back('\0');
                if (meta.lower_id != meta.lower_name) {
                    index.m_staticExtraPortHaystack.append(meta.lower_id);
                    index.m_staticExtraPortHaystack.push_back('\0');
                }
            } else {
                meta.lower_id = toAsciiLower(resId);
                index.m_staticExtraPortHaystack.append(meta.lower_id);
                index.m_staticExtraPortHaystack.push_back('\0');
            }
            const uint32_t slot = static_cast<uint32_t>(index.m_staticExtraPortMeta.size());
            index.m_staticExtraPortMetaByResId.emplace(resId, slot);
            index.m_staticExtraPortMeta.push_back(std::move(meta));
        }
    }
    if (index.m_hasAnyExtraPorts) {
        for (size_t i = 0; i < numMachines; ++i) {
            if (index.m_machineHasExtraPorts[i] == 0) {
                continue;
            }
            const Profile* prof = pkg.findProfile(pkg.machines[i].profile);
            if (prof == nullptr) {
                continue;
            }
            const uint32_t mIdx = static_cast<uint32_t>(i);
            bool hasDynamic = false;
            for (const auto& ep : prof->extra_ports) {
                if (ep.resource.has_value() && !ep.resource->empty()) {
                    if (auto mit = index.m_staticExtraPortMetaByResId.find(*ep.resource);
                        mit != index.m_staticExtraPortMetaByResId.end()) {
                        pushUniqueSorted(index.m_staticExtraPortMeta[mit->second].machine_indices, mIdx);
                    }
                } else if (ep.resource_param.has_value() || ep.resource_expr.has_value()) {
                    hasDynamic = true;
                }
            }
            if (hasDynamic) {
                pushUniqueSorted(index.m_dynamicExtraPortMachines, mIdx);
            }
        }
    }

    // Collect distinct non-empty categories sorted deterministically with naturalLess.
    {
        std::unordered_set<std::string> seenCats;
        for (const auto& recipe : pkg.recipes) {
            if (recipe.category.has_value() && !recipe.category->empty()) {
                if (seenCats.insert(*recipe.category).second) {
                    index.m_categories.push_back(*recipe.category);
                }
            }
        }
        std::sort(index.m_categories.begin(), index.m_categories.end(), naturalLess);
        index.m_byCategory.resize(index.m_categories.size());
        index.m_categoryIconMachineIds.resize(index.m_categories.size());
        index.m_categoryIndex.reserve(index.m_categories.size());
        for (size_t ci = 0; ci < index.m_categories.size(); ++ci) {
            const std::string& cat = index.m_categories[ci];
            index.m_categoryIndex[cat] = static_cast<uint32_t>(ci);
            if (auto cmIt = pkg.category_to_machines.find(cat);
                cmIt != pkg.category_to_machines.end() && !cmIt->second.empty()) {
                index.m_categoryIconMachineIds[ci] = cmIt->second.front();
            }
        }
    }

    std::vector<std::string> lowerCategories(index.m_categories.size());
    for (size_t ci = 0; ci < index.m_categories.size(); ++ci) {
        lowerCategories[ci] = toAsciiLower(index.m_categories[ci]);
    }

    index.m_spans.reserve(numRecipes);
    index.m_buf.reserve(numRecipes * 192);
    index.m_producing.reserve(pkg.resources.size());
    index.m_consuming.reserve(pkg.resources.size());
    index.m_recipeMachineOffsets.reserve(numRecipes + 1);
    index.m_recipeMachineIndices.reserve(numRecipes * 2);
    index.m_recipeCategoryIdx.assign(numRecipes, -1);

    auto appendResNameAndId = [&](const std::string& resId) {
        if (auto it = pkg.resource_index.find(resId); it != pkg.resource_index.end()) {
            const std::string& rName = lowerResourceNames[it->second];
            const std::string& rId = lowerResourceIds[it->second];
            index.m_buf.append(rName);
            index.m_buf.push_back('\0');
            if (rId != rName) {
                index.m_buf.append(rId);
                index.m_buf.push_back('\0');
            }
        } else {
            appendAsciiLower(index.m_buf, resId);
            index.m_buf.push_back('\0');
        }
    };

    for (size_t i = 0; i < numRecipes; ++i) {
        if ((i & 2047u) == 0) {
            if (isCancelled()) {
                return RecipeSearchIndex{};
            }
            if (progressCb) {
                progressCb(static_cast<float>(i) / static_cast<float>(numRecipes));
            }
        }
        const Recipe& recipe = pkg.recipes[i];
        const uint32_t recipeIdx = static_cast<uint32_t>(i);
        RecipeSpans span;

        // 1. Name + ID
        span.name_off = static_cast<uint32_t>(index.m_buf.size());
        appendAsciiLower(index.m_buf, recipe.name);
        span.name_only_end = static_cast<uint32_t>(index.m_buf.size());
        index.m_buf.push_back('\0');
        {
            const std::string idLower = toAsciiLower(recipe.id);
            const std::string_view nameView(
                index.m_buf.data() + span.name_off, span.name_only_end - span.name_off);
            if (!idLower.empty() && idLower != nameView) {
                index.m_buf.append(idLower);
                index.m_buf.push_back('\0');
            }
        }

        // 2. Inputs
        span.in_off = static_cast<uint32_t>(index.m_buf.size());
        for (const auto& port : recipe.in) {
            if (!port.res.has_value() || port.res->empty()) {
                continue;
            }
            const std::string& resId = *port.res;
            pushUniqueSorted(index.m_consuming[resId], recipeIdx);
            appendResNameAndId(resId);
        }

        // 3. Outputs
        span.out_off = static_cast<uint32_t>(index.m_buf.size());
        for (const auto& port : recipe.out) {
            if (!port.res.has_value() || port.res->empty()) {
                continue;
            }
            const std::string& resId = *port.res;
            pushUniqueSorted(index.m_producing[resId], recipeIdx);
            appendResNameAndId(resId);
        }

        // 4. Compatible machines (CSR + posting list + lowered names/ids)
        span.machine_off = static_cast<uint32_t>(index.m_buf.size());
        index.m_recipeMachineOffsets.push_back(static_cast<uint32_t>(index.m_recipeMachineIndices.size()));
        bool anyMachineHasExtraPorts = false;
        for (const std::string& mId : recipe.compatible_machine_ids) {
            auto mit = index.m_machineIndex.find(mId);
            if (mit == index.m_machineIndex.end()) {
                continue;
            }
            const uint32_t mIdx = mit->second;
            if (index.m_machineHasExtraPorts[mIdx] != 0) {
                anyMachineHasExtraPorts = true;
            }
            pushUniqueSorted(index.m_byMachine[mIdx], recipeIdx);
            index.m_recipeMachineIndices.push_back(mIdx);
            const std::string& mName = lowerMachineNames[mIdx];
            const std::string& mIdLower = lowerMachineIds[mIdx];
            index.m_buf.append(mName);
            index.m_buf.push_back('\0');
            if (mIdLower != mName) {
                index.m_buf.append(mIdLower);
                index.m_buf.push_back('\0');
            }
        }
        if (anyMachineHasExtraPorts) {
            index.m_recipesWithExtraPorts.push_back(recipeIdx);
        }

        // 5. Category
        span.cat_off = static_cast<uint32_t>(index.m_buf.size());
        if (recipe.category.has_value() && !recipe.category->empty()) {
            if (auto cit = index.m_categoryIndex.find(*recipe.category); cit != index.m_categoryIndex.end()) {
                const uint32_t cIdx = cit->second;
                index.m_recipeCategoryIdx[i] = static_cast<int32_t>(cIdx);
                pushUniqueSorted(index.m_byCategory[cIdx], recipeIdx);
                index.m_buf.append(lowerCategories[cIdx]);
                index.m_buf.push_back('\0');
            }
        }

        // 6. Setup items
        span.setup_off = static_cast<uint32_t>(index.m_buf.size());
        for (const auto& item : recipe.setup) {
            if (item.resource.empty()) {
                continue;
            }
            appendResNameAndId(item.resource);
        }

        span.end_off = static_cast<uint32_t>(index.m_buf.size());
        index.m_spans.push_back(span);
    }
    index.m_recipeMachineOffsets.push_back(static_cast<uint32_t>(index.m_recipeMachineIndices.size()));

    if (isCancelled()) {
        return RecipeSearchIndex{};
    }
    if (progressCb) {
        progressCb(1.0f);
    }

    return index;
}

std::string_view RecipeSearchIndex::haystack(uint32_t recipeIdx) const {
    if (recipeIdx >= m_spans.size()) return {};
    const RecipeSpans& s = m_spans[recipeIdx];
    return std::string_view(m_buf.data() + s.name_off, s.end_off - s.name_off);
}

std::string_view RecipeSearchIndex::nameOnlyField(uint32_t recipeIdx) const {
    if (recipeIdx >= m_spans.size()) return {};
    const RecipeSpans& s = m_spans[recipeIdx];
    return std::string_view(m_buf.data() + s.name_off, s.name_only_end - s.name_off);
}

std::string_view RecipeSearchIndex::nameField(uint32_t recipeIdx) const {
    if (recipeIdx >= m_spans.size()) return {};
    const RecipeSpans& s = m_spans[recipeIdx];
    return std::string_view(m_buf.data() + s.name_off, s.in_off - s.name_off);
}

std::string_view RecipeSearchIndex::inputField(uint32_t recipeIdx) const {
    if (recipeIdx >= m_spans.size()) return {};
    const RecipeSpans& s = m_spans[recipeIdx];
    return std::string_view(m_buf.data() + s.in_off, s.out_off - s.in_off);
}

std::string_view RecipeSearchIndex::outputField(uint32_t recipeIdx) const {
    if (recipeIdx >= m_spans.size()) return {};
    const RecipeSpans& s = m_spans[recipeIdx];
    return std::string_view(m_buf.data() + s.out_off, s.machine_off - s.out_off);
}

std::string_view RecipeSearchIndex::machineField(uint32_t recipeIdx) const {
    if (recipeIdx >= m_spans.size()) return {};
    const RecipeSpans& s = m_spans[recipeIdx];
    return std::string_view(m_buf.data() + s.machine_off, s.cat_off - s.machine_off);
}

std::string_view RecipeSearchIndex::categoryField(uint32_t recipeIdx) const {
    if (recipeIdx >= m_spans.size()) return {};
    const RecipeSpans& s = m_spans[recipeIdx];
    return std::string_view(m_buf.data() + s.cat_off, s.setup_off - s.cat_off);
}

std::string_view RecipeSearchIndex::setupField(uint32_t recipeIdx) const {
    if (recipeIdx >= m_spans.size()) return {};
    const RecipeSpans& s = m_spans[recipeIdx];
    return std::string_view(m_buf.data() + s.setup_off, s.end_off - s.setup_off);
}

bool RecipeSearchIndex::matchesLower(uint32_t recipeIdx, std::string_view lowerQuery) const {
    if (recipeIdx >= m_spans.size()) return false;
    if (lowerQuery.empty()) return true;
    if (lowerQuery.find('\0') != std::string_view::npos) return false;
    return haystack(recipeIdx).find(lowerQuery) != std::string_view::npos;
}

bool RecipeSearchIndex::matchesToken(uint32_t recipeIdx, const RecipeSearchToken& token) const {
    if (recipeIdx >= m_spans.size()) return false;
    if (token.text.empty()) return true;
    std::string_view field;
    switch (token.field) {
        case RecipeSearchField::Any:      field = haystack(recipeIdx); break;
        case RecipeSearchField::Name:     field = nameField(recipeIdx); break;
        case RecipeSearchField::Input:    field = inputField(recipeIdx); break;
        case RecipeSearchField::Output:   field = outputField(recipeIdx); break;
        case RecipeSearchField::Machine:  field = machineField(recipeIdx); break;
        case RecipeSearchField::Category: field = categoryField(recipeIdx); break;
        case RecipeSearchField::Setup:    field = setupField(recipeIdx); break;
    }
    return field.find(token.text) != std::string_view::npos;
}

bool RecipeSearchIndex::matchesQuery(uint32_t recipeIdx, const ParsedRecipeQuery& query) const {
    if (recipeIdx >= m_spans.size()) return false;
    for (const auto& tok : query.tokens) {
        if (!matchesToken(recipeIdx, tok)) {
            return false;
        }
    }
    return true;
}

const std::vector<uint32_t>& RecipeSearchIndex::producing(std::string_view resourceId) const {
    if (resourceId.empty()) return kEmptyIndexList;
    auto it = m_producing.find(std::string(resourceId));
    return (it != m_producing.end()) ? it->second : kEmptyIndexList;
}

const std::vector<uint32_t>& RecipeSearchIndex::consuming(std::string_view resourceId) const {
    if (resourceId.empty()) return kEmptyIndexList;
    auto it = m_consuming.find(std::string(resourceId));
    return (it != m_consuming.end()) ? it->second : kEmptyIndexList;
}

const std::vector<uint32_t>& RecipeSearchIndex::byMachine(size_t machineIdx) const {
    if (machineIdx >= m_byMachine.size()) return kEmptyIndexList;
    return m_byMachine[machineIdx];
}

const std::vector<uint32_t>& RecipeSearchIndex::byMachine(std::string_view machineId) const {
    if (machineId.empty()) return kEmptyIndexList;
    auto it = m_machineIndex.find(std::string(machineId));
    if (it == m_machineIndex.end()) return kEmptyIndexList;
    return m_byMachine[it->second];
}

std::span<const uint32_t> RecipeSearchIndex::recipeMachines(uint32_t recipeIdx) const {
    if (recipeIdx + 1 >= m_recipeMachineOffsets.size()) {
        return {};
    }
    const uint32_t begin = m_recipeMachineOffsets[recipeIdx];
    const uint32_t end = m_recipeMachineOffsets[recipeIdx + 1];
    return std::span<const uint32_t>(m_recipeMachineIndices.data() + begin, end - begin);
}

bool RecipeSearchIndex::recipeHasMachine(uint32_t recipeIdx, uint32_t machineIdx) const {
    for (uint32_t m : recipeMachines(recipeIdx)) {
        if (m == machineIdx) return true;
    }
    return false;
}

const std::string& RecipeSearchIndex::categoryIconMachineId(size_t categoryIdx) const {
    if (categoryIdx >= m_categoryIconMachineIds.size()) return kEmptyString;
    return m_categoryIconMachineIds[categoryIdx];
}

const std::vector<uint32_t>& RecipeSearchIndex::byCategory(size_t categoryIdx) const {
    if (categoryIdx >= m_byCategory.size()) return kEmptyIndexList;
    return m_byCategory[categoryIdx];
}

const std::vector<uint32_t>& RecipeSearchIndex::byCategory(std::string_view categoryId) const {
    if (categoryId.empty()) return kEmptyIndexList;
    auto it = m_categoryIndex.find(std::string(categoryId));
    if (it == m_categoryIndex.end()) return kEmptyIndexList;
    return m_byCategory[it->second];
}

int32_t RecipeSearchIndex::recipeCategoryIndex(uint32_t recipeIdx) const {
    if (recipeIdx >= m_recipeCategoryIdx.size()) return -1;
    return m_recipeCategoryIdx[recipeIdx];
}

bool RecipeSearchIndex::couldExtraPortsMatchResource(std::string_view resourceId) const {
    if (!m_hasAnyExtraPorts || resourceId.empty()) {
        return false;
    }
    if (m_hasDynamicExtraPortResource) {
        return true;
    }
    return m_staticExtraPortResources.find(std::string(resourceId)) != m_staticExtraPortResources.end();
}

bool RecipeSearchIndex::couldExtraPortsMatchToken(const RecipeSearchToken& token) const {
    if (!m_hasAnyExtraPorts || token.text.empty()) {
        return false;
    }
    if (token.field != RecipeSearchField::Any &&
        token.field != RecipeSearchField::Input &&
        token.field != RecipeSearchField::Output) {
        return false;
    }
    if (m_hasDynamicExtraPortResource) {
        return true;
    }
    return m_staticExtraPortHaystack.find(token.text) != std::string::npos;
}

const std::vector<uint32_t>& RecipeSearchIndex::staticExtraPortMachinesForResource(
    std::string_view resourceId) const {
    if (resourceId.empty()) {
        return kEmptyIndexList;
    }
    auto it = m_staticExtraPortMetaByResId.find(std::string(resourceId));
    if (it == m_staticExtraPortMetaByResId.end()) {
        return kEmptyIndexList;
    }
    return m_staticExtraPortMeta[it->second].machine_indices;
}

// ============================================================================
// RecipeSearchState
// ============================================================================

void RecipeSearchState::reset() {
    m_lastIndex = nullptr;
    m_lastRecipeCount = 0;
    m_initialized = false;
    m_lastHadVisibilityFilter = false;
    m_lastVisibilityRevision = 0;
    m_lastGlobalsRevision = 0;
    m_lastUsedExtraPorts = false;
    m_lastQuery = ParsedRecipeQuery{};
    m_lastQuickScope = RecipeSearchScope::Any;
    m_lastContextKind = RecipeSearchContextKind::All;
    m_lastContextResourceId.clear();
    m_lastEnumFilters.clear();
    m_lastTristateFilters.clear();
    m_lastRangeFilters.clear();
    m_lastActiveTabIndex = -1;
    m_lastSortKind = RecipePickerSortKind::Relevance;
    m_lastCustomSortIndex = -1;
    m_lastSortDescending = false;
    m_hasTabs = false;
    m_effectiveTabMode = RecipePickerTabMode::ByMachine;
    m_preTabResults.clear();
    m_tabCounts.clear();
    m_results.clear();
    m_lastSearchWasIncremental = false;
    m_lastCandidateCount = 0;
}

void RecipeSearchState::clearAllCaches() {
    reset();
    m_cachePkg = nullptr;
    m_cacheRecipeCount = 0;
    m_customTabMasks.clear();
    m_enumFilterMasks.clear();
    m_tristateFilterMasks.clear();
    m_rangeFilterValues.clear();
    m_customSortValues.clear();
    m_nameSortRank.clear();
    m_rowMetaPkg = nullptr;
    m_rowMetaGlobalsRev = 0;
    m_rowMetaCache.clear();
    m_visibleExtraPortsPkg = nullptr;
    m_visibleExtraPortsGlobalsRev = 0;
    m_visibleExtraPortsCache.clear();
    m_extraPorts = CachedExtraPorts{};
    m_stats = RecipeSearchStats{};
}

void RecipeSearchState::ensureCachePackage(const GamePackage& pkg, const RecipeSearchIndex& index) {
    if (m_cachePkg == &pkg && m_cacheRecipeCount == index.recipeCount()) {
        return;
    }
    m_cachePkg = &pkg;
    m_cacheRecipeCount = index.recipeCount();
    m_customTabMasks.assign(pkg.recipe_picker.tabs.custom_tabs.size(), CachedMask{});
    m_enumFilterMasks.assign(pkg.recipe_picker.filters.size(), {});
    m_tristateFilterMasks.assign(pkg.recipe_picker.filters.size(), CachedMask{});
    m_rangeFilterValues.assign(pkg.recipe_picker.filters.size(), CachedNumbers{});
    m_customSortValues.assign(pkg.recipe_picker.sorts.size(), CachedNumbers{});
    m_nameSortRank.clear();
    m_rowMetaCache.clear();
    m_rowMetaPkg = nullptr;
    m_rowMetaGlobalsRev = 0;
    m_visibleExtraPortsCache.clear();
    m_visibleExtraPortsPkg = nullptr;
    m_visibleExtraPortsGlobalsRev = 0;
    m_extraPorts = CachedExtraPorts{};
}

void RecipeSearchState::ensureExtraPortsCache(
    const GamePackage& pkg,
    const RecipeSearchIndex& index,
    const ResolvedGlobals& globals,
    uint64_t globalsRevision,
    const EntityVisibility* visibility,
    std::string_view contextResourceId,
    const ParsedRecipeQuery* query) {
    const bool hasVis = (visibility != nullptr && !visibility->all_visible);
    const uint64_t visRev = hasVis ? visibility->revision : 0;
    const bool cacheStale =
        !m_extraPorts.valid ||
        m_extraPorts.globals_revision != globalsRevision ||
        m_extraPorts.had_visibility_filter != hasVis ||
        (hasVis && m_extraPorts.visibility_revision != visRev);

    if (cacheStale) {
        m_extraPorts.valid = true;
        m_extraPorts.globals_revision = globalsRevision;
        m_extraPorts.had_visibility_filter = hasVis;
        m_extraPorts.visibility_revision = visRev;
        m_extraPorts.machine_evaluated.assign(pkg.machines.size(), 0);
        m_extraPorts.raw_entries.clear();
        m_extraPorts.resources.clear();
        m_extraPorts.resource_slot_by_id.clear();
        m_extraPorts.producing.clear();
        m_extraPorts.consuming.clear();
        m_extraPorts.recipe_offsets.clear();
        m_extraPorts.flat_entries.clear();
    }

    if (!index.hasAnyExtraPorts() || index.recipesWithExtraPorts().empty()) {
        return;
    }

    // Collect only the machines whose profile can actually produce/consume a relevant
    // extra_port for the active context resource or query tokens and have not yet been
    // evaluated for this (globalsRevision, visibilityRevision).
    std::vector<uint32_t> targetMachines;
    auto considerMachine = [&](uint32_t mIdx) {
        if (mIdx >= pkg.machines.size()) return;
        if (!index.machineHasExtraPorts(mIdx)) return;
        if (m_extraPorts.machine_evaluated[mIdx] != 0) return;
        if (hasVis && !visibility->isMachineVisible(mIdx)) return;
        if (index.byMachine(mIdx).empty()) {
            m_extraPorts.machine_evaluated[mIdx] = 1;
            return;
        }
        targetMachines.push_back(mIdx);
    };

    bool needDynamicMachines = false;
    if (!contextResourceId.empty()) {
        for (uint32_t mIdx : index.staticExtraPortMachinesForResource(contextResourceId)) {
            considerMachine(mIdx);
        }
        needDynamicMachines = true;
    }
    if (query != nullptr && !query->tokens.empty()) {
        for (const auto& tok : query->tokens) {
            if (tok.text.empty()) continue;
            if (tok.field != RecipeSearchField::Any &&
                tok.field != RecipeSearchField::Input &&
                tok.field != RecipeSearchField::Output) {
                continue;
            }
            needDynamicMachines = true;
            for (const auto& meta : index.staticExtraPortResources()) {
                if ((!meta.lower_name.empty() && meta.lower_name.find(tok.text) != std::string::npos) ||
                    meta.lower_id.find(tok.text) != std::string::npos) {
                    for (uint32_t mIdx : meta.machine_indices) {
                        considerMachine(mIdx);
                    }
                }
            }
        }
    }
    if (needDynamicMachines) {
        for (uint32_t mIdx : index.dynamicExtraPortMachines()) {
            considerMachine(mIdx);
        }
    }

    if (targetMachines.empty()) {
        return;
    }
    std::sort(targetMachines.begin(), targetMachines.end());
    targetMachines.erase(std::unique(targetMachines.begin(), targetMachines.end()), targetMachines.end());

    for (uint32_t mIdx : targetMachines) {
        m_extraPorts.machine_evaluated[mIdx] = 1;
    }
    ++m_stats.extra_ports_eval_runs;

    // Partition target machines into bounded recipe slices so heavy machines (e.g. 25k recipes)
    // load-balance evenly across worker threads when total work is large.
    struct WorkChunk {
        uint32_t machine_idx = 0;
        size_t offset = 0;
        size_t count = 0;
    };
    constexpr size_t kChunkSize = 4096;
    constexpr size_t kParallelThreshold = 4096;
    std::vector<WorkChunk> chunks;
    size_t totalPairs = 0;
    for (uint32_t mIdx : targetMachines) {
        const auto& recs = index.byMachine(mIdx);
        totalPairs += recs.size();
        for (size_t off = 0; off < recs.size(); off += kChunkSize) {
            chunks.push_back(WorkChunk{
                mIdx,
                off,
                std::min(kChunkSize, recs.size() - off)
            });
        }
    }

    struct LocalRawEntry {
        uint32_t recipe_idx = 0;
        uint32_t machine_idx = 0;
        bool is_input = true;
        double amount_per_craft = 0.0;
        std::string resource_id;
    };

    unsigned workerCount = 1;
    if (totalPairs >= kParallelThreshold && chunks.size() > 1) {
        const unsigned hw = std::thread::hardware_concurrency();
        if (hw > 1) {
            workerCount = std::min<unsigned>({hw, 8u, static_cast<unsigned>(chunks.size())});
        }
    }

    std::vector<std::vector<LocalRawEntry>> threadResults(workerCount);
    std::atomic<size_t> nextChunk{0};

    auto runWorker = [&](unsigned tid) {
        auto& outVec = threadResults[tid];
        while (true) {
            const size_t ci = nextChunk.fetch_add(1, std::memory_order_relaxed);
            if (ci >= chunks.size()) {
                break;
            }
            const WorkChunk& ch = chunks[ci];
            const auto& recs = index.byMachine(ch.machine_idx);
            const std::span<const uint32_t> slice(recs.data() + ch.offset, ch.count);
            evaluateMachineExtraPortsBatch(
                pkg,
                pkg.machines[ch.machine_idx],
                slice,
                globals,
                visibility,
                [&](uint32_t recipeIdx, const std::vector<EvaluatedExtraPortEntry>& machPorts) {
                    for (const auto& mp : machPorts) {
                        outVec.push_back(LocalRawEntry{
                            recipeIdx,
                            ch.machine_idx,
                            mp.is_input,
                            mp.amount_per_craft,
                            mp.resource_id
                        });
                    }
                });
        }
    };

    if (workerCount == 1) {
        runWorker(0);
    } else {
        std::vector<std::thread> threads;
        threads.reserve(workerCount - 1);
        for (unsigned t = 1; t < workerCount; ++t) {
            threads.emplace_back(runWorker, t);
        }
        runWorker(0);
        for (auto& th : threads) {
            th.join();
        }
    }

    size_t addedEntries = 0;
    for (const auto& vec : threadResults) {
        addedEntries += vec.size();
    }
    if (addedEntries == 0) {
        return;
    }

    auto internResource = [&](const std::string& resId) -> uint32_t {
        if (auto it = m_extraPorts.resource_slot_by_id.find(resId);
            it != m_extraPorts.resource_slot_by_id.end()) {
            return it->second;
        }
        const uint32_t slot = static_cast<uint32_t>(m_extraPorts.resources.size());
        ExtraPortResourceInfo info;
        info.resource_id = resId;
        if (const Resource* res = pkg.findResource(resId)) {
            info.lower_name = RecipeSearchIndex::toAsciiLower(res->name);
        }
        info.lower_id = RecipeSearchIndex::toAsciiLower(resId);
        m_extraPorts.resources.push_back(std::move(info));
        m_extraPorts.resource_slot_by_id.emplace(resId, slot);
        return slot;
    };

    m_extraPorts.raw_entries.reserve(m_extraPorts.raw_entries.size() + addedEntries);
    for (const auto& vec : threadResults) {
        for (const auto& e : vec) {
            const uint32_t resSlot = internResource(e.resource_id);
            m_extraPorts.raw_entries.push_back(RawRecipeExtraPort{
                e.recipe_idx,
                resSlot,
                e.machine_idx,
                e.is_input,
                e.amount_per_craft
            });
        }
    }

    // Rebuild the compact CSR table & per-resource posting lists from accumulated raw_entries.
    auto& rawEntries = m_extraPorts.raw_entries;
    std::sort(rawEntries.begin(), rawEntries.end(), [](const RawRecipeExtraPort& a, const RawRecipeExtraPort& b) {
        if (a.recipe_idx != b.recipe_idx) return a.recipe_idx < b.recipe_idx;
        if (a.res_slot != b.res_slot) return a.res_slot < b.res_slot;
        if (a.is_input != b.is_input) return a.is_input > b.is_input;
        return a.machine_idx < b.machine_idx;
    });

    auto machineOrderRank = [&](uint32_t recipeIdx, uint32_t mIdx) -> uint32_t {
        const auto compat = index.recipeMachines(recipeIdx);
        for (size_t i = 0; i < compat.size(); ++i) {
            if (compat[i] == mIdx) {
                return static_cast<uint32_t>(i);
            }
        }
        return std::numeric_limits<uint32_t>::max();
    };

    const size_t numRecipes = pkg.recipes.size();
    m_extraPorts.producing.clear();
    m_extraPorts.consuming.clear();
    m_extraPorts.recipe_offsets.assign(numRecipes + 1, 0);
    m_extraPorts.flat_entries.clear();
    m_extraPorts.flat_entries.reserve(rawEntries.size());

    size_t i = 0;
    uint32_t cursorRecipe = 0;
    while (i < rawEntries.size()) {
        const uint32_t recipeIdx = rawEntries[i].recipe_idx;
        while (cursorRecipe < recipeIdx) {
            ++cursorRecipe;
            m_extraPorts.recipe_offsets[cursorRecipe] =
                static_cast<uint32_t>(m_extraPorts.flat_entries.size());
        }

        size_t j = i;
        while (j < rawEntries.size() && rawEntries[j].recipe_idx == recipeIdx) {
            const uint32_t resSlot = rawEntries[j].res_slot;
            const bool isInput = rawEntries[j].is_input;
            double maxAmount = rawEntries[j].amount_per_craft;
            uint32_t bestMachine = rawEntries[j].machine_idx;
            uint32_t bestRank = std::numeric_limits<uint32_t>::max();
            bool rankComputed = false;

            size_t k = j + 1;
            while (k < rawEntries.size() &&
                   rawEntries[k].recipe_idx == recipeIdx &&
                   rawEntries[k].res_slot == resSlot &&
                   rawEntries[k].is_input == isInput) {
                if (rawEntries[k].amount_per_craft > maxAmount) {
                    maxAmount = rawEntries[k].amount_per_craft;
                }
                if (!rankComputed) {
                    bestRank = machineOrderRank(recipeIdx, bestMachine);
                    rankComputed = true;
                }
                const uint32_t candRank = machineOrderRank(recipeIdx, rawEntries[k].machine_idx);
                if (candRank < bestRank) {
                    bestRank = candRank;
                    bestMachine = rawEntries[k].machine_idx;
                }
                ++k;
            }

            m_extraPorts.flat_entries.push_back(RecipeExtraPortEntry{
                resSlot,
                bestMachine,
                isInput,
                maxAmount
            });
            const std::string& resId = m_extraPorts.resources[resSlot].resource_id;
            if (isInput) {
                pushUniqueSorted(m_extraPorts.consuming[resId], recipeIdx);
            } else {
                pushUniqueSorted(m_extraPorts.producing[resId], recipeIdx);
            }
            j = k;
        }
        i = j;
    }

    while (cursorRecipe < numRecipes) {
        ++cursorRecipe;
        m_extraPorts.recipe_offsets[cursorRecipe] =
            static_cast<uint32_t>(m_extraPorts.flat_entries.size());
    }
}

bool RecipeSearchState::matchesQueryWithExtraPorts(
    const RecipeSearchIndex& index,
    uint32_t recipeIdx,
    const ParsedRecipeQuery& query,
    const std::vector<uint8_t>& tokenExtraResMatch) const {
    if (tokenExtraResMatch.empty()) {
        return index.matchesQuery(recipeIdx, query);
    }
    const size_t resCount = m_extraPorts.resources.size();
    const bool hasOffsets = (recipeIdx + 1 < m_extraPorts.recipe_offsets.size());
    const uint32_t begin = hasOffsets ? m_extraPorts.recipe_offsets[recipeIdx] : 0;
    const uint32_t end = hasOffsets ? m_extraPorts.recipe_offsets[recipeIdx + 1] : 0;
    const bool hasExtra = (begin < end);

    for (size_t ti = 0; ti < query.tokens.size(); ++ti) {
        const auto& tok = query.tokens[ti];
        if (index.matchesToken(recipeIdx, tok)) {
            continue;
        }
        bool matchedExtra = false;
        if (hasExtra &&
            (tok.field == RecipeSearchField::Any ||
             tok.field == RecipeSearchField::Input ||
             tok.field == RecipeSearchField::Output)) {
            const size_t rowBase = ti * resCount;
            for (uint32_t ei = begin; ei < end; ++ei) {
                const RecipeExtraPortEntry& ep = m_extraPorts.flat_entries[ei];
                if (tok.field == RecipeSearchField::Input && !ep.is_input) continue;
                if (tok.field == RecipeSearchField::Output && ep.is_input) continue;
                if (tokenExtraResMatch[rowBase + ep.res_slot] != 0) {
                    matchedExtra = true;
                    break;
                }
            }
        }
        if (!matchedExtra) {
            return false;
        }
    }
    return true;
}

double RecipeSearchState::effectiveContextResourceQuantity(
    const GamePackage& pkg,
    uint32_t recipeIdx,
    RecipeSearchContextKind contextKind,
    std::string_view resourceId,
    bool useExtraPorts) const {
    double qty = computeContextResourceQuantity(pkg.recipes[recipeIdx], contextKind, resourceId);
    if (!useExtraPorts || contextKind == RecipeSearchContextKind::All || resourceId.empty() ||
        recipeIdx + 1 >= m_extraPorts.recipe_offsets.size()) {
        return qty;
    }
    const uint32_t begin = m_extraPorts.recipe_offsets[recipeIdx];
    const uint32_t end = m_extraPorts.recipe_offsets[recipeIdx + 1];
    if (begin >= end) {
        return qty;
    }
    const auto slotIt = m_extraPorts.resource_slot_by_id.find(std::string(resourceId));
    if (slotIt == m_extraPorts.resource_slot_by_id.end()) {
        return qty;
    }
    const uint32_t targetSlot = slotIt->second;
    const bool wantInput = (contextKind == RecipeSearchContextKind::ConsumingResource);
    for (uint32_t ei = begin; ei < end; ++ei) {
        const RecipeExtraPortEntry& ep = m_extraPorts.flat_entries[ei];
        if (ep.is_input == wantInput && ep.res_slot == targetSlot) {
            qty += ep.amount_per_craft;
        }
    }
    return qty;
}

const std::vector<uint8_t>& RecipeSearchState::ensureCustomTabMask(
    const GamePackage& pkg,
    size_t tabIdx,
    const ResolvedGlobals& globals,
    uint64_t globalsRevision) {
    CachedMask& entry = m_customTabMasks[tabIdx];
    const auto& tab = pkg.recipe_picker.tabs.custom_tabs[tabIdx];
    const bool depsOnGlobals = !tab.compiled_match.referenced_globals.empty();
    if (!entry.valid || (entry.depends_on_globals && entry.globals_revision != globalsRevision)) {
        ++m_stats.custom_tab_eval_runs;
        evaluateBatchBoolExpr(pkg, tab.compiled_match, globals, std::nullopt, false, entry.mask, m_stats);
        entry.valid = true;
        entry.depends_on_globals = depsOnGlobals;
        entry.globals_revision = globalsRevision;
    }
    return entry.mask;
}

const std::vector<uint8_t>& RecipeSearchState::ensureEnumFilterMask(
    const GamePackage& pkg,
    size_t filterIdx,
    const std::string& optionKey,
    const ResolvedGlobals& globals,
    uint64_t globalsRevision) {
    auto& byKey = m_enumFilterMasks[filterIdx];
    CachedMask& entry = byKey[optionKey];
    const auto& fdef = pkg.recipe_picker.filters[filterIdx];
    const bool depsOnGlobals = !fdef.compiled_match.referenced_globals.empty();
    if (!entry.valid || (entry.depends_on_globals && entry.globals_revision != globalsRevision)) {
        ++m_stats.filter_eval_runs;
        std::optional<expr::EvalValue> optVal =
            expr::EvalValue::option(fdef.option_set, optionKey);
        evaluateBatchBoolExpr(pkg, fdef.compiled_match, globals, optVal, true, entry.mask, m_stats);
        entry.valid = true;
        entry.depends_on_globals = depsOnGlobals;
        entry.globals_revision = globalsRevision;
    }
    return entry.mask;
}

const std::vector<uint8_t>& RecipeSearchState::ensureTristateFilterMask(
    const GamePackage& pkg,
    size_t filterIdx,
    const ResolvedGlobals& globals,
    uint64_t globalsRevision) {
    CachedMask& entry = m_tristateFilterMasks[filterIdx];
    const auto& fdef = pkg.recipe_picker.filters[filterIdx];
    const bool depsOnGlobals = !fdef.compiled_match.referenced_globals.empty();
    if (!entry.valid || (entry.depends_on_globals && entry.globals_revision != globalsRevision)) {
        ++m_stats.filter_eval_runs;
        evaluateBatchBoolExpr(pkg, fdef.compiled_match, globals, std::nullopt, false, entry.mask, m_stats);
        entry.valid = true;
        entry.depends_on_globals = depsOnGlobals;
        entry.globals_revision = globalsRevision;
    }
    return entry.mask;
}

const std::vector<double>& RecipeSearchState::ensureRangeFilterValues(
    const GamePackage& pkg,
    size_t filterIdx,
    const ResolvedGlobals& globals,
    uint64_t globalsRevision) {
    CachedNumbers& entry = m_rangeFilterValues[filterIdx];
    const auto& fdef = pkg.recipe_picker.filters[filterIdx];
    const bool depsOnGlobals = !fdef.compiled_match.referenced_globals.empty();
    if (!entry.valid || (entry.depends_on_globals && entry.globals_revision != globalsRevision)) {
        ++m_stats.filter_eval_runs;
        evaluateBatchNumberExpr(pkg, fdef.compiled_match, globals, entry.values, m_stats);
        entry.valid = true;
        entry.depends_on_globals = depsOnGlobals;
        entry.globals_revision = globalsRevision;
    }
    return entry.values;
}

const std::vector<double>& RecipeSearchState::ensureCustomSortValues(
    const GamePackage& pkg,
    size_t sortIdx,
    const ResolvedGlobals& globals,
    uint64_t globalsRevision) {
    CachedNumbers& entry = m_customSortValues[sortIdx];
    const auto& sdef = pkg.recipe_picker.sorts[sortIdx];
    const bool depsOnGlobals = !sdef.compiled_expr.referenced_globals.empty();
    if (!entry.valid || (entry.depends_on_globals && entry.globals_revision != globalsRevision)) {
        ++m_stats.sort_eval_runs;
        evaluateBatchNumberExpr(pkg, sdef.compiled_expr, globals, entry.values, m_stats);
        entry.valid = true;
        entry.depends_on_globals = depsOnGlobals;
        entry.globals_revision = globalsRevision;
    }
    return entry.values;
}

const std::vector<uint32_t>& RecipeSearchState::ensureNameSortRank(const GamePackage& pkg) {
    const size_t n = pkg.recipes.size();
    if (m_nameSortRank.size() == n) {
        return m_nameSortRank;
    }
    std::vector<uint32_t> order(n);
    for (size_t i = 0; i < n; ++i) {
        order[i] = static_cast<uint32_t>(i);
    }
    std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
        const std::string& na = pkg.recipes[a].name;
        const std::string& nb = pkg.recipes[b].name;
        if (na != nb) {
            return naturalLess(na, nb);
        }
        return a < b;
    });
    m_nameSortRank.assign(n, 0);
    for (size_t rank = 0; rank < n; ++rank) {
        m_nameSortRank[order[rank]] = static_cast<uint32_t>(rank);
    }
    return m_nameSortRank;
}

const std::vector<EvaluatedRecipeRowMeta>& RecipeSearchState::evaluateVisibleRowMeta(
    const GamePackage& pkg,
    uint32_t recipeIdx,
    const ResolvedGlobals* globals,
    uint64_t globalsRevision) {
    if (!pkg.recipe_picker.is_present || pkg.recipe_picker.row_meta.empty() ||
        recipeIdx >= pkg.recipes.size()) {
        return kEmptyRowMeta;
    }

    if (m_rowMetaPkg != &pkg || m_rowMetaGlobalsRev != globalsRevision) {
        m_rowMetaCache.clear();
        m_rowMetaPkg = &pkg;
        m_rowMetaGlobalsRev = globalsRevision;
    }

    if (auto it = m_rowMetaCache.find(recipeIdx); it != m_rowMetaCache.end()) {
        return it->second;
    }

    if (m_rowMetaCache.size() >= 512) {
        m_rowMetaCache.clear();
    }

    ResolvedGlobals fallbackGlobals;
    const ResolvedGlobals& activeGlobals = resolveEffectiveGlobalsRef(pkg, globals, fallbackGlobals);
    ++m_stats.row_meta_evaluations;
    auto [it, _] = m_rowMetaCache.emplace(
        recipeIdx,
        evaluateRecipePickerRowMeta(pkg, pkg.recipes[recipeIdx], activeGlobals));
    return it->second;
}

const std::vector<EvaluatedPort>& RecipeSearchState::evaluateVisibleExtraPorts(
    const GamePackage& pkg,
    const RecipeSearchIndex& index,
    uint32_t recipeIdx,
    const std::string& machineId,
    const ResolvedGlobals* globals,
    uint64_t globalsRevision) {
    if (!index.hasAnyExtraPorts() || recipeIdx >= pkg.recipes.size() || machineId.empty()) {
        return kEmptyEvaluatedPorts;
    }
    const Machine* mach = pkg.findMachine(machineId);
    if (mach == nullptr) {
        return kEmptyEvaluatedPorts;
    }
    const Profile* prof = pkg.findProfile(mach->profile);
    if (prof == nullptr || prof->extra_ports.empty()) {
        return kEmptyEvaluatedPorts;
    }

    if (m_visibleExtraPortsPkg != &pkg || m_visibleExtraPortsGlobalsRev != globalsRevision) {
        m_visibleExtraPortsCache.clear();
        m_visibleExtraPortsPkg = &pkg;
        m_visibleExtraPortsGlobalsRev = globalsRevision;
    }

    std::string cacheKey = std::to_string(recipeIdx);
    cacheKey.push_back(':');
    cacheKey.append(machineId);

    if (auto it = m_visibleExtraPortsCache.find(cacheKey); it != m_visibleExtraPortsCache.end()) {
        return it->second;
    }
    if (m_visibleExtraPortsCache.size() >= 512) {
        m_visibleExtraPortsCache.clear();
    }

    ResolvedGlobals fallbackGlobals;
    const ResolvedGlobals& activeGlobals = resolveEffectiveGlobalsRef(pkg, globals, fallbackGlobals);
    const Recipe& recipe = pkg.recipes[recipeIdx];
    std::vector<EvaluatedPort> activeExtra =
        evaluateNodeExtraPorts(pkg, machineId, recipe.id, activeGlobals);
    auto [it, _] = m_visibleExtraPortsCache.emplace(std::move(cacheKey), std::move(activeExtra));
    return it->second;
}

std::string RecipeSearchState::findCompatibleMachineForContext(
    const GamePackage& pkg,
    const RecipeSearchIndex& index,
    uint32_t recipeIdx,
    RecipeSearchContextKind contextKind,
    std::string_view resourceId,
    const ResolvedGlobals* globals,
    uint64_t globalsRevision,
    const EntityVisibility* visibility) {
    if (contextKind == RecipeSearchContextKind::All || resourceId.empty() ||
        recipeIdx >= pkg.recipes.size() || !index.couldExtraPortsMatchResource(resourceId)) {
        return {};
    }
    // If the recipe already matches statically, default machine selection is fine.
    if (computeContextResourceQuantity(pkg.recipes[recipeIdx], contextKind, resourceId) > 0.0) {
        return {};
    }
    ensureCachePackage(pkg, index);
    ResolvedGlobals fallbackGlobals;
    const ResolvedGlobals& activeGlobals = resolveEffectiveGlobalsRef(pkg, globals, fallbackGlobals);
    ensureExtraPortsCache(
        pkg, index, activeGlobals, globalsRevision, visibility, resourceId, nullptr);

    if (recipeIdx + 1 >= m_extraPorts.recipe_offsets.size()) {
        return {};
    }
    const auto slotIt = m_extraPorts.resource_slot_by_id.find(std::string(resourceId));
    if (slotIt == m_extraPorts.resource_slot_by_id.end()) {
        return {};
    }
    const uint32_t targetSlot = slotIt->second;
    const uint32_t begin = m_extraPorts.recipe_offsets[recipeIdx];
    const uint32_t end = m_extraPorts.recipe_offsets[recipeIdx + 1];
    const bool wantInput = (contextKind == RecipeSearchContextKind::ConsumingResource);
    for (uint32_t ei = begin; ei < end; ++ei) {
        const RecipeExtraPortEntry& ep = m_extraPorts.flat_entries[ei];
        if (ep.is_input == wantInput && ep.res_slot == targetSlot &&
            ep.machine_idx < pkg.machines.size()) {
            return pkg.machines[ep.machine_idx].id;
        }
    }
    return {};
}

bool RecipeSearchState::update(
    const GamePackage& pkg,
    const RecipeSearchIndex& index,
    const RecipePickerRequest& request) {
    ensureCachePackage(pkg, index);

    const ParsedRecipeQuery query = parseRecipeQuery(request.raw_query, request.quick_scope);
    const size_t totalRecipes = index.recipeCount();
    const bool hasVisFilter = (request.visibility != nullptr && !request.visibility->all_visible);
    const uint64_t visRevision = hasVisFilter ? request.visibility->revision : 0;

    // Canonicalize active pack filters (ignore inactive entries).
    std::unordered_map<std::string, std::string> activeEnumFilters;
    for (const auto& [fid, optKey] : request.enum_filters) {
        if (!optKey.empty()) {
            activeEnumFilters[fid] = optKey;
        }
    }
    std::unordered_map<std::string, RecipePickerTristate> activeTristateFilters;
    for (const auto& [fid, val] : request.tristate_filters) {
        if (val != RecipePickerTristate::Any) {
            activeTristateFilters[fid] = val;
        }
    }
    std::unordered_map<std::string, RecipePickerRangeValue> activeRangeFilters;
    for (const auto& [fid, rng] : request.range_filters) {
        if (rng.active()) {
            activeRangeFilters[fid] = rng;
        }
    }

    // Effective tab configuration
    const bool hasTabs = pkg.hasRecipePickerTabs();
    const RecipePickerTabMode tabMode =
        pkg.recipe_picker.tabs.is_explicit
            ? pkg.recipe_picker.tabs.mode
            : RecipePickerTabMode::ByMachine;
    size_t tabCount = 0;
    if (hasTabs) {
        switch (tabMode) {
            case RecipePickerTabMode::ByMachine:  tabCount = index.machineCount(); break;
            case RecipePickerTabMode::ByCategory: tabCount = index.categoryCount(); break;
            case RecipePickerTabMode::Custom:     tabCount = pkg.recipe_picker.tabs.custom_tabs.size(); break;
        }
    }
    int effectiveTabIdx = request.active_tab_index;
    if (!hasTabs || effectiveTabIdx < 0 || static_cast<size_t>(effectiveTabIdx) >= tabCount) {
        effectiveTabIdx = -1;
    }

    // Effective sort configuration
    const bool hasPinContext =
        (request.context_kind != RecipeSearchContextKind::All) &&
        !request.context_resource_id.empty();
    RecipePickerSortKind effectiveSort = request.sort_kind;
    int effectiveCustomSort = request.custom_sort_index;
    if (effectiveSort == RecipePickerSortKind::Custom &&
        (effectiveCustomSort < 0 || static_cast<size_t>(effectiveCustomSort) >= pkg.recipe_picker.sorts.size())) {
        effectiveSort = RecipePickerSortKind::Relevance;
        effectiveCustomSort = -1;
    }
    if (effectiveSort == RecipePickerSortKind::Quantity && !hasPinContext) {
        effectiveSort = RecipePickerSortKind::Relevance;
    }

    // Determine whether active profile `extra_ports` could contribute to context or query.
    const bool needExtraPortsForContext =
        hasPinContext && index.couldExtraPortsMatchResource(request.context_resource_id);
    bool needExtraPortsForQuery = false;
    if (index.hasAnyExtraPorts()) {
        for (const auto& tok : query.tokens) {
            if (index.couldExtraPortsMatchToken(tok)) {
                needExtraPortsForQuery = true;
                break;
            }
        }
    }
    const bool needExtraPorts = needExtraPortsForContext || needExtraPortsForQuery;

    // Determine whether active filters / custom tabs / custom sort / extra_ports depend on globals
    bool stageADependsOnGlobals = needExtraPorts || m_lastUsedExtraPorts;
    if (!stageADependsOnGlobals && hasTabs && tabMode == RecipePickerTabMode::Custom) {
        for (const auto& ctab : pkg.recipe_picker.tabs.custom_tabs) {
            if (!ctab.compiled_match.referenced_globals.empty()) {
                stageADependsOnGlobals = true;
                break;
            }
        }
    }
    if (!stageADependsOnGlobals) {
        for (const auto& fdef : pkg.recipe_picker.filters) {
            if (fdef.compiled_match.referenced_globals.empty()) continue;
            if ((fdef.type == RecipePickerFilterType::Enum && activeEnumFilters.contains(fdef.id)) ||
                (fdef.type == RecipePickerFilterType::Tristate && activeTristateFilters.contains(fdef.id)) ||
                (fdef.type == RecipePickerFilterType::Range && activeRangeFilters.contains(fdef.id))) {
                stageADependsOnGlobals = true;
                break;
            }
        }
    }
    const bool sortDependsOnGlobals =
        needExtraPortsForContext ||
        ((effectiveSort == RecipePickerSortKind::Custom) &&
         !pkg.recipe_picker.sorts[static_cast<size_t>(effectiveCustomSort)].compiled_expr.referenced_globals.empty());

    const bool sameIndex = m_initialized && m_lastIndex == &index && m_lastRecipeCount == totalRecipes;
    const bool sameVisibility = (m_lastHadVisibilityFilter == hasVisFilter) &&
                                (!hasVisFilter || m_lastVisibilityRevision == visRevision);
    const bool sameContext = sameIndex && sameVisibility &&
                             m_lastContextKind == request.context_kind &&
                             (request.context_kind == RecipeSearchContextKind::All ||
                              m_lastContextResourceId == request.context_resource_id);
    const bool samePackFilters = (m_lastEnumFilters == activeEnumFilters) &&
                                 (m_lastTristateFilters == activeTristateFilters) &&
                                 (m_lastRangeFilters == activeRangeFilters);
    const bool sameStageAGlobals = !stageADependsOnGlobals || (m_lastGlobalsRevision == request.globals_revision);
    const bool sameStageA = sameContext && samePackFilters && sameStageAGlobals && (m_lastQuery == query);
    const bool sameTab = sameStageA && (m_lastActiveTabIndex == effectiveTabIdx);
    const bool sameSortGlobals = !sortDependsOnGlobals || (m_lastGlobalsRevision == request.globals_revision);
    const bool sameSort = sameTab && sameSortGlobals &&
                          (m_lastSortKind == effectiveSort) &&
                          (effectiveSort != RecipePickerSortKind::Custom || m_lastCustomSortIndex == effectiveCustomSort) &&
                          (effectiveSort == RecipePickerSortKind::Relevance || m_lastSortDescending == request.sort_descending);

    if (sameSort) {
        return false;
    }

    ResolvedGlobals fallbackGlobalsStorage;
    const ResolvedGlobals* resolvedGlobalsPtr = nullptr;
    auto getGlobals = [&]() -> const ResolvedGlobals& {
        if (resolvedGlobalsPtr == nullptr) {
            resolvedGlobalsPtr = &resolveEffectiveGlobalsRef(pkg, request.globals, fallbackGlobalsStorage);
        }
        return *resolvedGlobalsPtr;
    };

    // ------------------------------------------------------------------------
    // Stage A: Pre-Tab Filtering (visibility + context + pack filters + query)
    // ------------------------------------------------------------------------
    if (needExtraPorts) {
        ensureExtraPortsCache(
            pkg,
            index,
            getGlobals(),
            request.globals_revision,
            request.visibility,
            needExtraPortsForContext ? request.context_resource_id : std::string_view{},
            needExtraPortsForQuery ? &query : nullptr);
    }

    if (!sameStageA) {
        // Prepare lazy-cached masks/arrays ONLY for currently active pack filters.
        struct ActiveMaskFilter {
            const std::vector<uint8_t>* mask = nullptr;
            bool expected = true;
        };
        struct ActiveRangeFilter {
            const std::vector<double>* values = nullptr;
            RecipePickerRangeValue bounds;
        };
        std::vector<ActiveMaskFilter> maskFilters;
        std::vector<ActiveRangeFilter> rangeFilters;

        for (size_t fi = 0; fi < pkg.recipe_picker.filters.size(); ++fi) {
            const auto& fdef = pkg.recipe_picker.filters[fi];
            if (fdef.type == RecipePickerFilterType::Enum) {
                if (auto it = activeEnumFilters.find(fdef.id); it != activeEnumFilters.end()) {
                    maskFilters.push_back(ActiveMaskFilter{
                        &ensureEnumFilterMask(pkg, fi, it->second, getGlobals(), request.globals_revision),
                        true});
                }
            } else if (fdef.type == RecipePickerFilterType::Tristate) {
                if (auto it = activeTristateFilters.find(fdef.id); it != activeTristateFilters.end()) {
                    maskFilters.push_back(ActiveMaskFilter{
                        &ensureTristateFilterMask(pkg, fi, getGlobals(), request.globals_revision),
                        it->second == RecipePickerTristate::Yes});
                }
            } else if (fdef.type == RecipePickerFilterType::Range) {
                if (auto it = activeRangeFilters.find(fdef.id); it != activeRangeFilters.end()) {
                    rangeFilters.push_back(ActiveRangeFilter{
                        &ensureRangeFilterValues(pkg, fi, getGlobals(), request.globals_revision),
                        it->second});
                }
            }
        }

        auto passesPackFilters = [&](uint32_t idx) -> bool {
            for (const auto& mf : maskFilters) {
                const bool bit = (idx < mf.mask->size()) && ((*mf.mask)[idx] != 0);
                if (bit != mf.expected) {
                    return false;
                }
            }
            for (const auto& rf : rangeFilters) {
                if (idx >= rf.values->size()) return false;
                const double v = (*rf.values)[idx];
                if (!std::isfinite(v)) return false;
                if (rf.bounds.min_val.has_value() && v < *rf.bounds.min_val - 1e-9) return false;
                if (rf.bounds.max_val.has_value() && v > *rf.bounds.max_val + 1e-9) return false;
            }
            return true;
        };

        // Precompute once per update which interned active extra-port resources match each token.
        std::vector<uint8_t> tokenExtraResMatch;
        if (needExtraPortsForQuery && !query.tokens.empty() && !m_extraPorts.resources.empty()) {
            const size_t resCount = m_extraPorts.resources.size();
            tokenExtraResMatch.assign(query.tokens.size() * resCount, 0);
            bool anyMatch = false;
            for (size_t ti = 0; ti < query.tokens.size(); ++ti) {
                const auto& tok = query.tokens[ti];
                if (tok.field != RecipeSearchField::Any &&
                    tok.field != RecipeSearchField::Input &&
                    tok.field != RecipeSearchField::Output) {
                    continue;
                }
                for (size_t ri = 0; ri < resCount; ++ri) {
                    const auto& info = m_extraPorts.resources[ri];
                    if ((!info.lower_name.empty() && info.lower_name.find(tok.text) != std::string::npos) ||
                        info.lower_id.find(tok.text) != std::string::npos) {
                        tokenExtraResMatch[ti * resCount + ri] = 1;
                        anyMatch = true;
                    }
                }
            }
            if (!anyMatch) {
                tokenExtraResMatch.clear();
            }
        }

        const bool canIncremental =
            sameContext && samePackFilters && sameStageAGlobals &&
            (m_lastUsedExtraPorts == needExtraPorts || m_lastQuery.empty()) &&
            isQueryStrictNarrowing(m_lastQuery, query);

        if (canIncremental) {
            m_lastSearchWasIncremental = true;
            m_lastCandidateCount = m_preTabResults.size();
            size_t writePos = 0;
            for (size_t i = 0; i < m_preTabResults.size(); ++i) {
                const uint32_t idx = m_preTabResults[i];
                if (matchesQueryWithExtraPorts(index, idx, query, tokenExtraResMatch)) {
                    m_preTabResults[writePos++] = idx;
                }
            }
            m_preTabResults.resize(writePos);
        } else {
            m_lastSearchWasIncremental = false;
            m_preTabResults.clear();

            const bool hasPackFilters = !maskFilters.empty() || !rangeFilters.empty();

            if (request.context_kind == RecipeSearchContextKind::All) {
                m_lastCandidateCount = totalRecipes;
                if (query.empty() && !hasVisFilter && !hasPackFilters) {
                    m_preTabResults.resize(totalRecipes);
                    for (size_t i = 0; i < totalRecipes; ++i) {
                        m_preTabResults[i] = static_cast<uint32_t>(i);
                    }
                } else {
                    m_preTabResults.reserve(std::min<size_t>(totalRecipes, 1024));
                    for (size_t i = 0; i < totalRecipes; ++i) {
                        if (hasVisFilter && !request.visibility->isRecipeVisible(i)) {
                            continue;
                        }
                        const uint32_t idx = static_cast<uint32_t>(i);
                        if (hasPackFilters && !passesPackFilters(idx)) {
                            continue;
                        }
                        if (!query.empty() &&
                            !matchesQueryWithExtraPorts(index, idx, query, tokenExtraResMatch)) {
                            continue;
                        }
                        m_preTabResults.push_back(idx);
                    }
                }
            } else {
                const std::vector<uint32_t>& staticCandidates =
                    (request.context_kind == RecipeSearchContextKind::ProducingResource)
                        ? index.producing(request.context_resource_id)
                        : index.consuming(request.context_resource_id);
                std::vector<uint32_t> mergedCandidates;
                const std::vector<uint32_t>* candidatesPtr = &staticCandidates;
                if (needExtraPortsForContext) {
                    const auto& extraMap =
                        (request.context_kind == RecipeSearchContextKind::ProducingResource)
                            ? m_extraPorts.producing
                            : m_extraPorts.consuming;
                    if (auto eit = extraMap.find(std::string(request.context_resource_id));
                        eit != extraMap.end() && !eit->second.empty()) {
                        mergedCandidates.reserve(staticCandidates.size() + eit->second.size());
                        std::set_union(
                            staticCandidates.begin(), staticCandidates.end(),
                            eit->second.begin(), eit->second.end(),
                            std::back_inserter(mergedCandidates));
                        candidatesPtr = &mergedCandidates;
                    }
                }
                const std::vector<uint32_t>& candidates = *candidatesPtr;
                m_lastCandidateCount = candidates.size();
                if (query.empty() && !hasVisFilter && !hasPackFilters) {
                    m_preTabResults = candidates;
                } else {
                    m_preTabResults.reserve(candidates.size());
                    for (uint32_t idx : candidates) {
                        if (hasVisFilter && !request.visibility->isRecipeVisible(idx)) {
                            continue;
                        }
                        if (hasPackFilters && !passesPackFilters(idx)) {
                            continue;
                        }
                        if (!query.empty() &&
                            !matchesQueryWithExtraPorts(index, idx, query, tokenExtraResMatch)) {
                            continue;
                        }
                        m_preTabResults.push_back(idx);
                    }
                }
            }
        }

        // Recompute live per-tab match counts over pre-tab matches.
        m_hasTabs = hasTabs;
        m_effectiveTabMode = tabMode;
        m_tabCounts.assign(tabCount, 0);
        if (hasTabs && tabCount > 0) {
            if (tabMode == RecipePickerTabMode::ByMachine) {
                for (uint32_t idx : m_preTabResults) {
                    for (uint32_t mIdx : index.recipeMachines(idx)) {
                        if (mIdx < tabCount) {
                            ++m_tabCounts[mIdx];
                        }
                    }
                }
            } else if (tabMode == RecipePickerTabMode::ByCategory) {
                for (uint32_t idx : m_preTabResults) {
                    const int32_t cIdx = index.recipeCategoryIndex(idx);
                    if (cIdx >= 0 && static_cast<size_t>(cIdx) < tabCount) {
                        ++m_tabCounts[static_cast<size_t>(cIdx)];
                    }
                }
            } else if (tabMode == RecipePickerTabMode::Custom) {
                for (size_t ti = 0; ti < tabCount; ++ti) {
                    const auto& mask = ensureCustomTabMask(pkg, ti, getGlobals(), request.globals_revision);
                    size_t cnt = 0;
                    for (uint32_t idx : m_preTabResults) {
                        if (idx < mask.size() && mask[idx] != 0) {
                            ++cnt;
                        }
                    }
                    m_tabCounts[ti] = cnt;
                }
            }
        }
    } else {
        m_lastSearchWasIncremental = false;
        m_lastCandidateCount = m_preTabResults.size();
    }

    // ------------------------------------------------------------------------
    // Stage B: Apply Active Tab Selection
    // ------------------------------------------------------------------------
    if (!sameTab || !sameSort) {
        m_results.clear();
        if (effectiveTabIdx < 0) {
            m_results = m_preTabResults;
        } else if (tabMode == RecipePickerTabMode::ByMachine) {
            const uint32_t targetMachine = static_cast<uint32_t>(effectiveTabIdx);
            if (m_preTabResults.size() == totalRecipes) {
                m_results = index.byMachine(targetMachine);
            } else {
                m_results.reserve(m_tabCounts[targetMachine]);
                for (uint32_t idx : m_preTabResults) {
                    if (index.recipeHasMachine(idx, targetMachine)) {
                        m_results.push_back(idx);
                    }
                }
            }
        } else if (tabMode == RecipePickerTabMode::ByCategory) {
            const int32_t targetCat = effectiveTabIdx;
            if (m_preTabResults.size() == totalRecipes) {
                m_results = index.byCategory(static_cast<size_t>(targetCat));
            } else {
                m_results.reserve(m_tabCounts[static_cast<size_t>(targetCat)]);
                for (uint32_t idx : m_preTabResults) {
                    if (index.recipeCategoryIndex(idx) == targetCat) {
                        m_results.push_back(idx);
                    }
                }
            }
        } else if (tabMode == RecipePickerTabMode::Custom) {
            const auto& mask = ensureCustomTabMask(
                pkg, static_cast<size_t>(effectiveTabIdx), getGlobals(), request.globals_revision);
            m_results.reserve(m_tabCounts[static_cast<size_t>(effectiveTabIdx)]);
            for (uint32_t idx : m_preTabResults) {
                if (idx < mask.size() && mask[idx] != 0) {
                    m_results.push_back(idx);
                }
            }
        }

        // --------------------------------------------------------------------
        // Stage C: Apply Sort
        // --------------------------------------------------------------------
        if (m_results.size() > 1) {
            switch (effectiveSort) {
                case RecipePickerSortKind::Relevance: {
                    if (hasPinContext) {
                        if (query.empty()) {
                            std::vector<std::pair<double, uint32_t>> keyed;
                            keyed.reserve(m_results.size());
                            for (uint32_t idx : m_results) {
                                keyed.emplace_back(
                                    effectiveContextResourceQuantity(
                                        pkg, idx, request.context_kind, request.context_resource_id,
                                        needExtraPortsForContext),
                                    idx);
                            }
                            std::sort(keyed.begin(), keyed.end(), [](const auto& a, const auto& b) {
                                if (a.first != b.first) {
                                    return a.first > b.first;
                                }
                                return a.second < b.second;
                            });
                            for (size_t i = 0; i < keyed.size(); ++i) {
                                m_results[i] = keyed[i].second;
                            }
                        } else {
                            struct ContextRelevanceKey {
                                uint32_t tier = 0;
                                double qty = 0.0;
                                uint32_t nameLen = 0;
                                uint32_t idx = 0;
                            };
                            std::vector<ContextRelevanceKey> keyed;
                            keyed.reserve(m_results.size());
                            for (uint32_t idx : m_results) {
                                ContextRelevanceKey k;
                                k.tier = computeRelevanceTier(index, idx, query);
                                k.qty = effectiveContextResourceQuantity(
                                    pkg, idx, request.context_kind, request.context_resource_id,
                                    needExtraPortsForContext);
                                k.nameLen = static_cast<uint32_t>(
                                    std::min<size_t>(index.nameOnlyField(idx).size(), 0xFFFFu));
                                k.idx = idx;
                                keyed.push_back(k);
                            }
                            std::sort(keyed.begin(), keyed.end(), [](const auto& a, const auto& b) {
                                if (a.tier != b.tier) return a.tier < b.tier;
                                if (a.qty != b.qty) return a.qty > b.qty;
                                if (a.nameLen != b.nameLen) return a.nameLen < b.nameLen;
                                return a.idx < b.idx;
                            });
                            for (size_t i = 0; i < keyed.size(); ++i) {
                                m_results[i] = keyed[i].idx;
                            }
                        }
                    } else if (!query.empty()) {
                        std::vector<uint64_t> keyed;
                        keyed.reserve(m_results.size());
                        for (uint32_t idx : m_results) {
                            const uint64_t tier = computeRelevanceTier(index, idx, query);
                            const uint64_t nameLen =
                                std::min<uint64_t>(index.nameOnlyField(idx).size(), 0xFFFFu);
                            const uint64_t packed = (tier << 48) | (nameLen << 32) | static_cast<uint64_t>(idx);
                            keyed.push_back(packed);
                        }
                        std::sort(keyed.begin(), keyed.end());
                        for (size_t i = 0; i < keyed.size(); ++i) {
                            m_results[i] = static_cast<uint32_t>(keyed[i] & 0xFFFFFFFFu);
                        }
                    }
                    break;
                }
                case RecipePickerSortKind::Quantity: {
                    std::vector<std::pair<double, uint32_t>> keyed;
                    keyed.reserve(m_results.size());
                    for (uint32_t idx : m_results) {
                        keyed.emplace_back(
                            effectiveContextResourceQuantity(
                                pkg, idx, request.context_kind, request.context_resource_id,
                                needExtraPortsForContext),
                            idx);
                    }
                    const bool desc = request.sort_descending;
                    std::sort(keyed.begin(), keyed.end(), [desc](const auto& a, const auto& b) {
                        if (a.first != b.first) {
                            return desc ? (a.first > b.first) : (a.first < b.first);
                        }
                        return a.second < b.second;
                    });
                    for (size_t i = 0; i < keyed.size(); ++i) {
                        m_results[i] = keyed[i].second;
                    }
                    break;
                }
                case RecipePickerSortKind::Name: {
                    const auto& rank = ensureNameSortRank(pkg);
                    const bool desc = request.sort_descending;
                    std::sort(m_results.begin(), m_results.end(), [&](uint32_t a, uint32_t b) {
                        return desc ? (rank[a] > rank[b]) : (rank[a] < rank[b]);
                    });
                    break;
                }
                case RecipePickerSortKind::CraftTime: {
                    const bool desc = request.sort_descending;
                    std::sort(m_results.begin(), m_results.end(), [&](uint32_t a, uint32_t b) {
                        const double ta = pkg.recipes[a].time_seconds;
                        const double tb = pkg.recipes[b].time_seconds;
                        if (ta != tb) {
                            return desc ? (ta > tb) : (ta < tb);
                        }
                        return a < b;
                    });
                    break;
                }
                case RecipePickerSortKind::Inputs: {
                    const bool desc = request.sort_descending;
                    std::sort(m_results.begin(), m_results.end(), [&](uint32_t a, uint32_t b) {
                        const auto& ra = pkg.recipes[a];
                        const auto& rb = pkg.recipes[b];
                        if (ra.in.size() != rb.in.size()) {
                            return desc ? (ra.in.size() > rb.in.size()) : (ra.in.size() < rb.in.size());
                        }
                        const double totA = ra.input_items_total + ra.input_fluids_total;
                        const double totB = rb.input_items_total + rb.input_fluids_total;
                        if (totA != totB) {
                            return desc ? (totA > totB) : (totA < totB);
                        }
                        return a < b;
                    });
                    break;
                }
                case RecipePickerSortKind::Custom: {
                    const auto& vals = ensureCustomSortValues(
                        pkg, static_cast<size_t>(effectiveCustomSort), getGlobals(), request.globals_revision);
                    const bool desc = request.sort_descending;
                    std::sort(m_results.begin(), m_results.end(), [&](uint32_t a, uint32_t b) {
                        const double va = (a < vals.size()) ? vals[a] : std::numeric_limits<double>::quiet_NaN();
                        const double vb = (b < vals.size()) ? vals[b] : std::numeric_limits<double>::quiet_NaN();
                        const bool fa = std::isfinite(va);
                        const bool fb = std::isfinite(vb);
                        if (fa != fb) {
                            return fa; // Finite values always sort before missing/NaN
                        }
                        if (fa && va != vb) {
                            return desc ? (va > vb) : (va < vb);
                        }
                        return a < b;
                    });
                    break;
                }
            }
        }
    }

    m_lastIndex = &index;
    m_lastRecipeCount = totalRecipes;
    m_initialized = true;
    m_lastHadVisibilityFilter = hasVisFilter;
    m_lastVisibilityRevision = visRevision;
    m_lastGlobalsRevision = request.globals_revision;
    m_lastUsedExtraPorts = needExtraPorts;
    m_lastQuery = query;
    m_lastQuickScope = request.quick_scope;
    m_lastContextKind = request.context_kind;
    m_lastContextResourceId = (request.context_kind == RecipeSearchContextKind::All)
        ? std::string{}
        : std::string(request.context_resource_id);
    m_lastEnumFilters = std::move(activeEnumFilters);
    m_lastTristateFilters = std::move(activeTristateFilters);
    m_lastRangeFilters = std::move(activeRangeFilters);
    m_lastActiveTabIndex = effectiveTabIdx;
    m_lastSortKind = effectiveSort;
    m_lastCustomSortIndex = effectiveCustomSort;
    m_lastSortDescending = request.sort_descending;
    return true;
}

bool RecipeSearchState::update(
    const RecipeSearchIndex& index,
    std::string_view rawQuery,
    RecipeSearchContextKind contextKind,
    std::string_view contextResourceId,
    const EntityVisibility* visibility) {
    const ParsedRecipeQuery query = parseRecipeQuery(rawQuery, RecipeSearchScope::Any);
    const size_t totalRecipes = index.recipeCount();
    const bool hasVisFilter = (visibility != nullptr && !visibility->all_visible);
    const uint64_t visRevision = hasVisFilter ? visibility->revision : 0;

    const bool sameIndex = m_initialized &&
                           m_lastIndex == &index &&
                           m_lastRecipeCount == totalRecipes;
    const bool sameVisibility = (m_lastHadVisibilityFilter == hasVisFilter) &&
                                (!hasVisFilter || m_lastVisibilityRevision == visRevision);
    const bool sameContext = sameIndex &&
                             sameVisibility &&
                             m_lastContextKind == contextKind &&
                             m_lastEnumFilters.empty() &&
                             m_lastTristateFilters.empty() &&
                             m_lastRangeFilters.empty() &&
                             m_lastActiveTabIndex == -1 &&
                             m_lastSortKind == RecipePickerSortKind::Relevance &&
                             (contextKind == RecipeSearchContextKind::All ||
                              m_lastContextResourceId == contextResourceId);

    if (sameContext && m_lastQuery == query) {
        return false;
    }

    if (sameContext && isQueryStrictNarrowing(m_lastQuery, query)) {
        m_lastSearchWasIncremental = true;
        m_lastCandidateCount = m_preTabResults.size();
        size_t writePos = 0;
        for (size_t i = 0; i < m_preTabResults.size(); ++i) {
            const uint32_t idx = m_preTabResults[i];
            if (index.matchesQuery(idx, query)) {
                m_preTabResults[writePos++] = idx;
            }
        }
        m_preTabResults.resize(writePos);
    } else {
        m_lastSearchWasIncremental = false;
        m_preTabResults.clear();

        if (contextKind == RecipeSearchContextKind::All) {
            m_lastCandidateCount = totalRecipes;
            if (query.empty()) {
                if (!hasVisFilter) {
                    m_preTabResults.resize(totalRecipes);
                    for (size_t i = 0; i < totalRecipes; ++i) {
                        m_preTabResults[i] = static_cast<uint32_t>(i);
                    }
                } else {
                    m_preTabResults.reserve(totalRecipes);
                    for (size_t i = 0; i < totalRecipes; ++i) {
                        if (visibility->isRecipeVisible(i)) {
                            m_preTabResults.push_back(static_cast<uint32_t>(i));
                        }
                    }
                }
            } else {
                for (size_t i = 0; i < totalRecipes; ++i) {
                    if (hasVisFilter && !visibility->isRecipeVisible(i)) {
                        continue;
                    }
                    const uint32_t idx = static_cast<uint32_t>(i);
                    if (index.matchesQuery(idx, query)) {
                        m_preTabResults.push_back(idx);
                    }
                }
            }
        } else {
            const std::vector<uint32_t>& candidates =
                (contextKind == RecipeSearchContextKind::ProducingResource)
                    ? index.producing(contextResourceId)
                    : index.consuming(contextResourceId);
            m_lastCandidateCount = candidates.size();
            if (query.empty() && !hasVisFilter) {
                m_preTabResults = candidates;
            } else {
                m_preTabResults.reserve(candidates.size());
                for (uint32_t idx : candidates) {
                    if (hasVisFilter && !visibility->isRecipeVisible(idx)) {
                        continue;
                    }
                    if (query.empty() || index.matchesQuery(idx, query)) {
                        m_preTabResults.push_back(idx);
                    }
                }
            }
        }
    }

    m_results = m_preTabResults;
    m_lastIndex = &index;
    m_lastRecipeCount = totalRecipes;
    m_initialized = true;
    m_lastHadVisibilityFilter = hasVisFilter;
    m_lastVisibilityRevision = visRevision;
    m_lastQuery = query;
    m_lastQuickScope = RecipeSearchScope::Any;
    m_lastContextKind = contextKind;
    m_lastContextResourceId = (contextKind == RecipeSearchContextKind::All)
        ? std::string{}
        : std::string(contextResourceId);
    m_lastEnumFilters.clear();
    m_lastTristateFilters.clear();
    m_lastRangeFilters.clear();
    m_lastActiveTabIndex = -1;
    m_lastSortKind = RecipePickerSortKind::Relevance;
    m_lastCustomSortIndex = -1;
    m_lastSortDescending = false;
    return true;
}

} // namespace gamedata

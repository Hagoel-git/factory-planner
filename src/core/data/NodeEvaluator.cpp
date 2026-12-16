#include "core/data/NodeEvaluator.h"

#include "core/expr/ExprDiagnostic.h"
#include "core/expr/ExprEvaluator.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <sstream>
#include <unordered_set>

namespace gamedata {

namespace {

void upgradeStatus(EvalStatus& current, EvalStatus incoming) {
    if (static_cast<int>(incoming) > static_cast<int>(current)) {
        current = incoming;
    }
}

void lockAllPortsInactive(NodeEval& nodeEval) {
    for (auto& p : nodeEval.ports) {
        p.active = false;
        p.amount_per_craft = 0.0;
    }
}

void populateMachineEnv(const Machine& machine, expr::EvalEnv& env) {
    env.machine.id = machine.id;
    env.machine.speed = machine.speed;
    env.machine.attrs = machine.attrs;
}

void populateRecipeEnv(const Recipe& recipe, expr::EvalEnv& env) {
    env.recipe.id = recipe.id;
    env.recipe.time = recipe.time_seconds;
    env.recipe.time_raw = recipe.time_raw;
    env.recipe.input_items_total = recipe.input_items_total;
    env.recipe.input_fluids_total = recipe.input_fluids_total;
    env.recipe.output_items_total = recipe.output_items_total;
    env.recipe.output_fluids_total = recipe.output_fluids_total;
    env.recipe.attrs = recipe.attrs;
}

void populateMachineAndRecipeEnv(
    const Machine& machine,
    const Recipe& recipe,
    expr::EvalEnv& env) {
    populateMachineEnv(machine, env);
    populateRecipeEnv(recipe, env);
}

bool evalVisibilityBoolExpr(
    const BoolOrExpr& be,
    const ResolvedGlobals& globals,
    const expr::EvalEnv& env) {
    if (!be.is_present) {
        return true;
    }
    if (be.is_literal) {
        return be.literal_value;
    }
    if (!be.compiled_expr.isValid()) {
        return true;
    }
    for (const std::string& gid : be.compiled_expr.referenced_globals) {
        auto stIt = globals.status_by_global.find(gid);
        if (stIt != globals.status_by_global.end() &&
            (stIt->second == EvalStatus::ERROR || stIt->second == EvalStatus::BLOCKED)) {
            return true; // Fail open in pickers on broken/blocked globals
        }
    }
    expr::EvalResult res = expr::evaluate(be.compiled_expr, env);
    if (!res.ok || !res.value.isBool()) {
        return true;
    }
    return res.value.asBool();
}

void bindRecipePortToEnv(const RecipePort& p, expr::PortEvalInfo& outPort) {
    outPort = expr::PortEvalInfo{};
    outPort.dir = p.dir;
    outPort.amount = p.amount;
    outPort.chance = p.chance;
    outPort.catalyst = p.catalyst;
    outPort.index = static_cast<double>(p.index);
    outPort.base_resource = p.res;
    outPort.resource = std::nullopt;
    outPort.attrs = p.attrs;
}

const RecipePort* findUniquePortForResourceParam(
    const Recipe& recipe,
    std::string_view paramId) {
    for (const auto& p : recipe.in) {
        if (p.resource_param.has_value() && *p.resource_param == paramId) {
            return &p;
        }
    }
    for (const auto& p : recipe.out) {
        if (p.resource_param.has_value() && *p.resource_param == paramId) {
            return &p;
        }
    }
    return nullptr;
}

// Propagates any WARNING, BLOCKED, or ERROR status from globals referenced by `cexpr`.
// Returns false if evaluation must stop immediately due to a BLOCKED or ERROR global.
bool propagateReferencedGlobalStatuses(
    const expr::CompiledExpr& cexpr,
    const ResolvedGlobals& globals,
    std::unordered_set<std::string>& warnedGlobalsOnNode,
    EvalStatus& inOutStatus,
    std::vector<EvalMessage>& inOutMessages) {
    for (const std::string& gid : cexpr.referenced_globals) {
        auto st_it = globals.status_by_global.find(gid);
        if (st_it == globals.status_by_global.end()) {
            continue;
        }
        EvalStatus gst = st_it->second;
        if (gst == EvalStatus::ERROR || gst == EvalStatus::BLOCKED) {
            upgradeStatus(inOutStatus, gst);
            auto msg_it = globals.messages_by_global.find(gid);
            if (msg_it != globals.messages_by_global.end()) {
                for (const auto& m : msg_it->second) {
                    inOutMessages.push_back(m);
                }
            }
            return false;
        }
        if (gst == EvalStatus::WARNING && warnedGlobalsOnNode.insert(gid).second) {
            upgradeStatus(inOutStatus, EvalStatus::WARNING);
            auto msg_it = globals.messages_by_global.find(gid);
            if (msg_it != globals.messages_by_global.end()) {
                for (const auto& m : msg_it->second) {
                    inOutMessages.push_back(m);
                }
            }
        }
    }
    return true;
}

bool referencesAnyFailedParam(
    const expr::CompiledExpr& cexpr,
    const std::unordered_set<std::string>* failedParams) {
    if (failedParams == nullptr || failedParams->empty()) {
        return false;
    }
    for (const std::string& pid : cexpr.referenced_params) {
        if (failedParams->count(pid) > 0) {
            return true;
        }
    }
    return false;
}

void bindHiddenDefault(
    const GamePackage& pkg,
    const ParameterDef& pdef,
    ParamValue& outParamVal,
    expr::EvalValue& outEvalVal) {
    switch (pdef.type) {
        case ParameterType::Number: {
            double v = (pdef.has_default && pdef.default_value.isNumber())
                ? expr::normalizeZero(pdef.default_value.asNumber())
                : 0.0;
            outParamVal = ParamValue::number(v);
            outEvalVal = expr::EvalValue::number(v);
            return;
        }
        case ParameterType::Int: {
            double v = (pdef.has_default && pdef.default_value.isNumber())
                ? expr::normalizeZero(std::round(pdef.default_value.asNumber()))
                : 0.0;
            outParamVal = ParamValue::number(v);
            outEvalVal = expr::EvalValue::number(v);
            return;
        }
        case ParameterType::Bool: {
            bool v = (pdef.has_default && pdef.default_value.isBool())
                ? pdef.default_value.asBool()
                : false;
            outParamVal = ParamValue::boolean(v);
            outEvalVal = expr::EvalValue::boolean(v);
            return;
        }
        case ParameterType::Enum: {
            if (pdef.has_default) {
                if (pdef.default_value.isNull()) {
                    outParamVal = ParamValue::null();
                    outEvalVal = expr::EvalValue::option(pdef.option_set, std::nullopt);
                    return;
                }
                if (pdef.default_value.isString()) {
                    const std::string& k = pdef.default_value.asString();
                    outParamVal = ParamValue::string(k);
                    outEvalVal = expr::EvalValue::option(pdef.option_set, k);
                    return;
                }
            }
            if (pdef.allow_none) {
                outParamVal = ParamValue::null();
                outEvalVal = expr::EvalValue::option(pdef.option_set, std::nullopt);
                return;
            }
            const OptionSet* os = pkg.findOptionSet(pdef.option_set);
            if (os != nullptr && !os->options.empty()) {
                const std::string& firstKey = os->options.front().key;
                outParamVal = ParamValue::string(firstKey);
                outEvalVal = expr::EvalValue::option(pdef.option_set, firstKey);
                return;
            }
            outParamVal = ParamValue::null();
            outEvalVal = expr::EvalValue::option(pdef.option_set, std::nullopt);
            return;
        }
        case ParameterType::ResourceChoice: {
            if (pdef.has_default) {
                if (pdef.default_value.isNull()) {
                    outParamVal = ParamValue::null();
                    outEvalVal = expr::EvalValue::resource(std::nullopt);
                    return;
                }
                if (pdef.default_value.isString()) {
                    const std::string& r = pdef.default_value.asString();
                    outParamVal = ParamValue::string(r);
                    outEvalVal = expr::EvalValue::resource(r);
                    return;
                }
            }
            if (pdef.allow_none) {
                outParamVal = ParamValue::null();
                outEvalVal = expr::EvalValue::resource(std::nullopt);
                return;
            }
            if (!pdef.candidate_resources.empty()) {
                const std::string& firstRes = pdef.candidate_resources.front();
                outParamVal = ParamValue::string(firstRes);
                outEvalVal = expr::EvalValue::resource(firstRes);
                return;
            }
            outParamVal = ParamValue::null();
            outEvalVal = expr::EvalValue::resource(std::nullopt);
            return;
        }
        case ParameterType::Slots: {
            if (pdef.has_default && pdef.default_value.isSlots()) {
                const auto& defSlots = pdef.default_value.asSlots();
                outParamVal = ParamValue::slots(defSlots);
                outEvalVal = expr::EvalValue::slots(pdef.option_set, defSlots);
                return;
            }
            outParamVal = ParamValue::slots({});
            outEvalVal = expr::EvalValue::slots(pdef.option_set, {});
            return;
        }
    }
}

struct SingleParamResolution {
    EvalStatus status = EvalStatus::OK;
    std::vector<EvalMessage> messages;
    bool visible = true;
    EvaluatedParamUi ui;
    ParamValue resolved_param;
    expr::EvalValue eval_value;
    bool deferred_by_failed_param = false;
};

template <typename Items, typename KeyGetter, typename Predicate>
bool collectAllowedUiKeys(
    const Items& items,
    const BoolOrExpr& allowedIf,
    bool alwaysCheckPredicate,
    KeyGetter&& getKey,
    Predicate&& predicate,
    const bool& fatalSubExpr,
    std::vector<std::string>& outKeys) {
    outKeys.clear();
    if (!allowedIf.is_present || (allowedIf.is_literal && allowedIf.literal_value)) {
        if (!alwaysCheckPredicate) {
            outKeys.reserve(items.size());
            for (const auto& item : items) {
                outKeys.push_back(getKey(item));
            }
            return true;
        }
    } else if (allowedIf.is_literal && !allowedIf.literal_value) {
        return true;
    }

    for (const auto& item : items) {
        const std::string& key = getKey(item);
        if (predicate(key)) {
            outKeys.push_back(key);
        } else if (fatalSubExpr) {
            outKeys.clear();
            return false;
        }
    }
    return true;
}

SingleParamResolution resolveSingleParamOrGlobal(
    const GamePackage& pkg,
    const ParameterDef& pdef,
    bool isGlobal,
    const Recipe* recipe,
    const std::unordered_map<std::string, ParamValue>& storedValues,
    const ResolvedGlobals& resolvedGlobalsSoFar,
    std::unordered_set<std::string>& warnedGlobals,
    expr::EvalEnv& env,
    std::string_view nodeLabel,
    std::string_view recipeId,
    const std::unordered_set<std::string>* failedParams = nullptr) {
    SingleParamResolution out;
    const std::string sourcePrefix = (isGlobal ? "globals/" : "parameters/") + pdef.id;
    const std::string displayLabel = pdef.label.empty() ? pdef.id : pdef.label;

    auto addMsg = [&](EvalStatus sev, std::string text, std::string subField = {}) {
        upgradeStatus(out.status, sev);
        std::string src = subField.empty() ? sourcePrefix : (sourcePrefix + "/" + subField);
        out.messages.push_back(EvalMessage{sev, std::move(text), std::move(src)});
    };

    auto addRuntimeError = [&](std::string errText, std::string subField) {
        std::string src = sourcePrefix + "/" + subField;
        std::string formatted = expr::formatRuntimeError(nodeLabel, errText, src, recipeId);
        addMsg(EvalStatus::ERROR, std::move(formatted), std::move(subField));
    };

    // Port-bound resource_choice binding (§3.1, §4.5 Step 1)
    bool boundPort = false;
    if (!isGlobal && pdef.type == ParameterType::ResourceChoice && pdef.is_port_bound) {
        const RecipePort* rport = (recipe != nullptr)
            ? findUniquePortForResourceParam(*recipe, pdef.id)
            : nullptr;
        if (rport == nullptr) {
            // Automatically treated as hidden when unused by the current recipe
            out.visible = false;
            out.ui.visible = false;
            bindHiddenDefault(pkg, pdef, out.resolved_param, out.eval_value);
            return out;
        }
        bindRecipePortToEnv(*rport, env.port);
        boundPort = true;
    }

    struct PortCleanupScope {
        bool active;
        expr::EvalEnv& env;
        ~PortCleanupScope() {
            if (active) {
                env.port = expr::PortEvalInfo{};
            }
        }
    } portScope{boundPort, env};

    // 1. Evaluate visible_if first (§3.1, §4.5 Step 1)
    out.visible = true;
    if (pdef.visible_if.is_present) {
        if (pdef.visible_if.is_literal) {
            out.visible = pdef.visible_if.literal_value;
        } else {
            if (!propagateReferencedGlobalStatuses(
                    pdef.visible_if.compiled_expr, resolvedGlobalsSoFar,
                    warnedGlobals, out.status, out.messages)) {
                return out;
            }
            if (referencesAnyFailedParam(pdef.visible_if.compiled_expr, failedParams)) {
                out.visible = false;
                out.ui.visible = false;
                out.deferred_by_failed_param = true;
                return out;
            }
            expr::EvalResult vres = expr::evaluate(pdef.visible_if.compiled_expr, env);
            if (!vres.ok) {
                addRuntimeError(vres.error, "visible_if");
                return out;
            }
            out.visible = vres.value.asBool();
        }
    }

    out.ui.visible = out.visible;
    if (!out.visible) {
        bindHiddenDefault(pkg, pdef, out.resolved_param, out.eval_value);
        return out;
    }

    // 2. Visible parameter validation & clamping / fallback
    auto storedIt = storedValues.find(pdef.id);
    const bool hasStored = (storedIt != storedValues.end());
    const ParamValue* storedPtr = hasStored ? &storedIt->second : nullptr;

    switch (pdef.type) {
        case ParameterType::Number:
        case ParameterType::Int: {
            bool hasMin = pdef.min.is_present;
            bool hasMax = pdef.max.is_present;
            bool deferredBounds = false;
            double minVal = 0.0;
            double maxVal = 0.0;

            auto evalScalarBound = [&](const ScalarOrExpr& bound,
                                       const char* fieldName,
                                       const char* nonFiniteMsg,
                                       bool& hasBound,
                                       double& outVal) -> bool {
                if (!hasBound) {
                    return true;
                }
                if (bound.is_literal) {
                    outVal = bound.literal_value;
                    return true;
                }
                if (!propagateReferencedGlobalStatuses(
                        bound.compiled_expr, resolvedGlobalsSoFar,
                        warnedGlobals, out.status, out.messages)) {
                    return false;
                }
                if (referencesAnyFailedParam(bound.compiled_expr, failedParams)) {
                    hasBound = false;
                    deferredBounds = true;
                    return true;
                }
                expr::EvalResult bres = expr::evaluate(bound.compiled_expr, env);
                if (!bres.ok || !std::isfinite(bres.value.asNumber())) {
                    addRuntimeError(bres.ok ? nonFiniteMsg : bres.error, fieldName);
                    return false;
                }
                outVal = bres.value.asNumber();
                return true;
            };

            if (!evalScalarBound(pdef.min, "min", "non-finite min bound", hasMin, minVal)) {
                return out;
            }
            if (!evalScalarBound(pdef.max, "max", "non-finite max bound", hasMax, maxVal)) {
                return out;
            }

            if (pdef.type == ParameterType::Int) {
                if (hasMin) minVal = std::ceil(minVal - 1e-9);
                if (hasMax) maxVal = std::floor(maxVal + 1e-9);
            }

            if (hasMin && hasMax && minVal > maxVal) {
                std::ostringstream oss;
                oss << "min (" << minVal << ") > max (" << maxVal << ") for parameter '" << pdef.id << "'";
                addRuntimeError(oss.str(), "min");
                return out;
            }

            out.ui.has_min = hasMin;
            out.ui.has_max = hasMax;
            out.ui.min_val = hasMin ? minVal : 0.0;
            out.ui.max_val = hasMax ? maxVal : 0.0;

            if (deferredBounds) {
                out.deferred_by_failed_param = true;
                return out;
            }

            double defVal = (pdef.has_default && pdef.default_value.isNumber())
                ? pdef.default_value.asNumber()
                : 0.0;
            if (pdef.type == ParameterType::Int) {
                defVal = std::round(defVal);
            }

            double val = defVal;
            if (hasStored) {
                if (!storedPtr->isNumber() || !std::isfinite(storedPtr->asNumber())) {
                    addMsg(EvalStatus::WARNING,
                           "Invalid stored value for parameter '" + displayLabel + "', using default");
                    val = defVal;
                } else {
                    val = storedPtr->asNumber();
                    if (pdef.type == ParameterType::Int) {
                        double rounded = std::round(val);
                        if (std::abs(val - rounded) > 1e-9) {
                            addMsg(EvalStatus::WARNING,
                                   "Non-integer stored value for int parameter '" + displayLabel +
                                       "', rounding to " + std::to_string(static_cast<int64_t>(rounded)));
                        }
                        val = rounded;
                    }
                    if ((hasMin && val < minVal) || (hasMax && val > maxVal)) {
                        if (hasMin && val < minVal) val = minVal;
                        if (hasMax && val > maxVal) val = maxVal;
                        addMsg(EvalStatus::WARNING,
                               "Value for parameter '" + displayLabel + "' clamped to bounds");
                    }
                }
            }

            if (hasMin && val < minVal) val = minVal;
            if (hasMax && val > maxVal) val = maxVal;
            val = expr::normalizeZero(val);

            out.resolved_param = ParamValue::number(val);
            out.eval_value = expr::EvalValue::number(val);
            return out;
        }

        case ParameterType::Bool: {
            bool defVal = (pdef.has_default && pdef.default_value.isBool())
                ? pdef.default_value.asBool()
                : false;
            bool val = defVal;
            if (hasStored) {
                if (!storedPtr->isBool()) {
                    addMsg(EvalStatus::WARNING,
                           "Invalid stored value for bool parameter '" + displayLabel + "', using default");
                } else {
                    val = storedPtr->asBool();
                }
            }
            out.resolved_param = ParamValue::boolean(val);
            out.eval_value = expr::EvalValue::boolean(val);
            return out;
        }

        case ParameterType::Enum: {
            if (pdef.allowed_if.is_present && !pdef.allowed_if.is_literal &&
                referencesAnyFailedParam(pdef.allowed_if.compiled_expr, failedParams)) {
                out.deferred_by_failed_param = true;
                return out;
            }
            const OptionSet* os = pkg.findOptionSet(pdef.option_set);
            bool fatalSubExpr = false;

            auto isOptionAllowed = [&](std::string_view key) -> bool {
                if (os == nullptr || os->findOption(key) == nullptr) {
                    return false;
                }
                if (!pdef.allowed_if.is_present) {
                    return true;
                }
                if (pdef.allowed_if.is_literal) {
                    return pdef.allowed_if.literal_value;
                }
                if (!propagateReferencedGlobalStatuses(
                        pdef.allowed_if.compiled_expr, resolvedGlobalsSoFar,
                        warnedGlobals, out.status, out.messages)) {
                    fatalSubExpr = true;
                    return false;
                }
                env.option_value = expr::EvalValue::option(pdef.option_set, std::string(key));
                expr::EvalResult ares = expr::evaluate(pdef.allowed_if.compiled_expr, env);
                env.option_value = std::nullopt;
                if (!ares.ok) {
                    addRuntimeError(ares.error, "allowed_if");
                    fatalSubExpr = true;
                    return false;
                }
                return ares.value.asBool();
            };

            bool resolved = false;
            std::optional<std::string> chosenKey;
            bool storedFailed = false;

            if (hasStored) {
                if (storedPtr->isNull()) {
                    if (pdef.allow_none) {
                        resolved = true;
                        chosenKey = std::nullopt;
                    } else {
                        storedFailed = true;
                    }
                } else if (storedPtr->isString()) {
                    if (isOptionAllowed(storedPtr->asString())) {
                        resolved = true;
                        chosenKey = storedPtr->asString();
                    } else if (fatalSubExpr) {
                        return out;
                    } else {
                        storedFailed = true;
                    }
                } else {
                    storedFailed = true;
                }
            }

            if (!resolved) {
                // Step F1: Try declared default
                if (pdef.has_default) {
                    if (pdef.default_value.isNull() && pdef.allow_none) {
                        resolved = true;
                        chosenKey = std::nullopt;
                    } else if (pdef.default_value.isString()) {
                        if (isOptionAllowed(pdef.default_value.asString())) {
                            resolved = true;
                            chosenKey = pdef.default_value.asString();
                        } else if (fatalSubExpr) {
                            return out;
                        }
                    }
                }
            }

            if (!resolved && os != nullptr) {
                // Step F2: Try first option in declaration order passing allowed_if
                for (const auto& opt : os->options) {
                    if (isOptionAllowed(opt.key)) {
                        resolved = true;
                        chosenKey = opt.key;
                        break;
                    }
                    if (fatalSubExpr) {
                        return out;
                    }
                }
            }

            if (!resolved) {
                // Step F3: null if allow_none, else BLOCKED
                if (pdef.allow_none) {
                    resolved = true;
                    chosenKey = std::nullopt;
                } else {
                    addMsg(EvalStatus::BLOCKED,
                           "No allowed value for parameter '" + displayLabel + "'");
                    return out;
                }
            }

            if (storedFailed) {
                addMsg(EvalStatus::WARNING,
                       "Stored value for parameter '" + displayLabel +
                           "' is not allowed; using fallback value");
            }

            if (os != nullptr && !collectAllowedUiKeys(
                    os->options,
                    pdef.allowed_if,
                    false,
                    [](const auto& opt) -> const std::string& { return opt.key; },
                    [&](std::string_view key) { return isOptionAllowed(key); },
                    fatalSubExpr,
                    out.ui.allowed_options)) {
                return out;
            }

            if (chosenKey.has_value()) {
                out.resolved_param = ParamValue::string(*chosenKey);
            } else {
                out.resolved_param = ParamValue::null();
            }
            out.eval_value = expr::EvalValue::option(pdef.option_set, chosenKey);
            return out;
        }

        case ParameterType::ResourceChoice: {
            if (pdef.allowed_if.is_present && !pdef.allowed_if.is_literal &&
                referencesAnyFailedParam(pdef.allowed_if.compiled_expr, failedParams)) {
                out.deferred_by_failed_param = true;
                return out;
            }
            bool fatalSubExpr = false;

            auto isResourceAllowed = [&](std::string_view resId) -> bool {
                auto candIt = std::find(
                    pdef.candidate_resources.begin(),
                    pdef.candidate_resources.end(),
                    resId);
                if (candIt == pdef.candidate_resources.end()) {
                    return false;
                }
                if (pkg.findResource(resId) == nullptr) {
                    return false;
                }
                if (!pdef.allowed_if.is_present) {
                    return true;
                }
                if (pdef.allowed_if.is_literal) {
                    return pdef.allowed_if.literal_value;
                }
                if (!propagateReferencedGlobalStatuses(
                        pdef.allowed_if.compiled_expr, resolvedGlobalsSoFar,
                        warnedGlobals, out.status, out.messages)) {
                    fatalSubExpr = true;
                    return false;
                }
                env.option_value = expr::EvalValue::resource(std::string(resId));
                expr::EvalResult ares = expr::evaluate(pdef.allowed_if.compiled_expr, env);
                env.option_value = std::nullopt;
                if (!ares.ok) {
                    addRuntimeError(ares.error, "allowed_if");
                    fatalSubExpr = true;
                    return false;
                }
                return ares.value.asBool();
            };

            bool resolved = false;
            std::optional<std::string> chosenRes;
            bool storedFailed = false;

            if (hasStored) {
                if (storedPtr->isNull()) {
                    if (pdef.allow_none) {
                        resolved = true;
                        chosenRes = std::nullopt;
                    } else {
                        storedFailed = true;
                    }
                } else if (storedPtr->isString()) {
                    if (isResourceAllowed(storedPtr->asString())) {
                        resolved = true;
                        chosenRes = storedPtr->asString();
                    } else if (fatalSubExpr) {
                        return out;
                    } else {
                        storedFailed = true;
                    }
                } else {
                    storedFailed = true;
                }
            }

            if (!resolved) {
                // Step F1: Try declared default
                if (pdef.has_default) {
                    if (pdef.default_value.isNull() && pdef.allow_none) {
                        resolved = true;
                        chosenRes = std::nullopt;
                    } else if (pdef.default_value.isString()) {
                        if (isResourceAllowed(pdef.default_value.asString())) {
                            resolved = true;
                            chosenRes = pdef.default_value.asString();
                        } else if (fatalSubExpr) {
                            return out;
                        }
                    }
                }
            }

            if (!resolved) {
                // Step F2: Try first candidate resource in declaration order passing allowed_if
                for (const std::string& cand : pdef.candidate_resources) {
                    if (isResourceAllowed(cand)) {
                        resolved = true;
                        chosenRes = cand;
                        break;
                    }
                    if (fatalSubExpr) {
                        return out;
                    }
                }
            }

            if (!resolved) {
                // Step F3: null if allow_none, else BLOCKED
                if (pdef.allow_none) {
                    resolved = true;
                    chosenRes = std::nullopt;
                } else {
                    addMsg(EvalStatus::BLOCKED,
                           "No allowed value for parameter '" + displayLabel + "'");
                    return out;
                }
            }

            if (chosenRes.has_value() && pkg.findResource(*chosenRes) == nullptr) {
                addRuntimeError("resource '" + *chosenRes + "' missing from loaded data", "resources");
                return out;
            }

            if (storedFailed) {
                addMsg(EvalStatus::WARNING,
                       "Stored value for parameter '" + displayLabel +
                           "' is not allowed; using fallback value");
            }

            if (!collectAllowedUiKeys(
                    pdef.candidate_resources,
                    pdef.allowed_if,
                    true,
                    [](const std::string& cand) -> const std::string& { return cand; },
                    [&](std::string_view resId) { return isResourceAllowed(resId); },
                    fatalSubExpr,
                    out.ui.allowed_resources)) {
                return out;
            }

            if (chosenRes.has_value()) {
                out.resolved_param = ParamValue::string(*chosenRes);
            } else {
                out.resolved_param = ParamValue::null();
            }
            out.eval_value = expr::EvalValue::resource(chosenRes);
            return out;
        }

        case ParameterType::Slots: {
            double countVal = 0.0;
            if (pdef.count.is_literal) {
                countVal = pdef.count.literal_value;
            } else {
                if (!propagateReferencedGlobalStatuses(
                        pdef.count.compiled_expr, resolvedGlobalsSoFar,
                        warnedGlobals, out.status, out.messages)) {
                    return out;
                }
                if (referencesAnyFailedParam(pdef.count.compiled_expr, failedParams)) {
                    out.deferred_by_failed_param = true;
                    return out;
                }
                expr::EvalResult cres = expr::evaluate(pdef.count.compiled_expr, env);
                if (!cres.ok) {
                    addRuntimeError(cres.error, "count");
                    return out;
                }
                countVal = cres.value.asNumber();
            }

            if (!std::isfinite(countVal) || std::abs(countVal - std::round(countVal)) > 1e-9) {
                addRuntimeError("slots.count must evaluate to an integer in [0, 64]", "count");
                return out;
            }
            int64_t countInt = std::llround(countVal);
            if (countInt < 0 || countInt > 64) {
                addRuntimeError(
                    "slots.count evaluated to " + std::to_string(countInt) + " (must be in [0, 64])",
                    "count");
                return out;
            }
            const size_t activeCount = static_cast<size_t>(countInt);
            out.ui.slot_count = activeCount;

            if (pdef.allowed_if.is_present && !pdef.allowed_if.is_literal &&
                referencesAnyFailedParam(pdef.allowed_if.compiled_expr, failedParams)) {
                out.deferred_by_failed_param = true;
                return out;
            }

            ParamValue::SlotsArray inputSlots;
            if (hasStored) {
                if (!storedPtr->isSlots()) {
                    addMsg(EvalStatus::WARNING,
                           "Invalid stored value for slots parameter '" + displayLabel + "', using default");
                    if (pdef.has_default && pdef.default_value.isSlots()) {
                        inputSlots = pdef.default_value.asSlots();
                    }
                } else {
                    inputSlots = storedPtr->asSlots();
                    for (size_t i = activeCount; i < inputSlots.size(); ++i) {
                        if (inputSlots[i].has_value() && !inputSlots[i]->empty()) {
                            addMsg(EvalStatus::WARNING,
                                   "Non-empty slot beyond active count (" +
                                       std::to_string(activeCount) + ") ignored for parameter '" +
                                       displayLabel + "'");
                            break;
                        }
                    }
                }
            } else if (pdef.has_default && pdef.default_value.isSlots()) {
                inputSlots = pdef.default_value.asSlots();
            }

            const OptionSet* os = pkg.findOptionSet(pdef.option_set);
            bool fatalSubExpr = false;

            auto isSlotOptionAllowed = [&](std::string_view key) -> bool {
                if (os == nullptr || os->findOption(key) == nullptr) {
                    return false;
                }
                if (!pdef.allowed_if.is_present) {
                    return true;
                }
                if (pdef.allowed_if.is_literal) {
                    return pdef.allowed_if.literal_value;
                }
                if (!propagateReferencedGlobalStatuses(
                        pdef.allowed_if.compiled_expr, resolvedGlobalsSoFar,
                        warnedGlobals, out.status, out.messages)) {
                    fatalSubExpr = true;
                    return false;
                }
                env.option_value = expr::EvalValue::option(pdef.option_set, std::string(key));
                expr::EvalResult ares = expr::evaluate(pdef.allowed_if.compiled_expr, env);
                env.option_value = std::nullopt;
                if (!ares.ok) {
                    addRuntimeError(ares.error, "allowed_if");
                    fatalSubExpr = true;
                    return false;
                }
                return ares.value.asBool();
            };

            ParamValue::SlotsArray resolvedSlots(activeCount, std::nullopt);
            for (size_t i = 0; i < activeCount; ++i) {
                if (i >= inputSlots.size() || !inputSlots[i].has_value() || inputSlots[i]->empty()) {
                    resolvedSlots[i] = std::nullopt;
                    continue;
                }
                const std::string& skey = *inputSlots[i];
                if (isSlotOptionAllowed(skey)) {
                    resolvedSlots[i] = skey;
                } else if (fatalSubExpr) {
                    return out;
                } else {
                    resolvedSlots[i] = std::nullopt;
                    addMsg(EvalStatus::WARNING,
                           "Option '" + skey + "' in slot " + std::to_string(i) +
                               " is not allowed for parameter '" + displayLabel + "'; cleared to empty");
                }
            }

            if (os != nullptr && !collectAllowedUiKeys(
                    os->options,
                    pdef.allowed_if,
                    false,
                    [](const auto& opt) -> const std::string& { return opt.key; },
                    [&](std::string_view key) { return isSlotOptionAllowed(key); },
                    fatalSubExpr,
                    out.ui.allowed_options)) {
                return out;
            }

            if (!pdef.allow_empty) {
                for (size_t i = 0; i < activeCount; ++i) {
                    if (!resolvedSlots[i].has_value()) {
                        addMsg(EvalStatus::BLOCKED,
                               "No allowed value for parameter '" + displayLabel + "'");
                        return out;
                    }
                }
            }

            out.resolved_param = ParamValue::slots(resolvedSlots);
            out.eval_value = expr::EvalValue::slots(pdef.option_set, std::move(resolvedSlots));
            return out;
        }
    }

    return out;
}

} // namespace

ResolvedGlobals resolveProjectGlobals(
    const GamePackage& pkg,
    const std::unordered_map<std::string, ParamValue>& storedGlobals,
    const std::unordered_set<std::string>& invalidRawGlobalIds) {
    ResolvedGlobals result;
    expr::EvalEnv env = expr::EvalEnv::withBase(pkg.base_eval_env);

    for (const std::string& gid : pkg.global_eval_order) {
        const ParameterDef* gdef = pkg.findGlobal(gid);
        if (gdef == nullptr) {
            continue;
        }
        std::unordered_set<std::string> warnedGlobals;
        SingleParamResolution gres = resolveSingleParamOrGlobal(
            pkg, *gdef, true, nullptr, storedGlobals,
            result, warnedGlobals, env, "Project Globals", {});

        if (invalidRawGlobalIds.count(gid) > 0 &&
            storedGlobals.find(gid) == storedGlobals.end()) {
            upgradeStatus(gres.status, EvalStatus::WARNING);
            gres.messages.push_back(EvalMessage{
                EvalStatus::WARNING,
                "Global parameter '" + gid + "' failed validation; using schema default.",
                "globals/" + gid
            });
        }

        result.visible[gid] = gres.visible;
        result.param_ui[gid] = std::move(gres.ui);
        result.status_by_global[gid] = gres.status;
        if (!gres.messages.empty()) {
            result.messages_by_global[gid] = std::move(gres.messages);
        }
        if (gres.status == EvalStatus::OK || gres.status == EvalStatus::WARNING) {
            result.resolved_values[gid] = gres.resolved_param;
            result.eval_values[gid] = gres.eval_value;
            env.globals[gid] = gres.eval_value;
        }
    }

    return result;
}

std::unordered_map<std::string, ParamValue> resolveInitialNodeParams(
    const GamePackage& pkg,
    std::string_view machineId,
    std::string_view recipeId,
    const ResolvedGlobals* globals) {
    std::unordered_map<std::string, ParamValue> initialParams;
    const Machine* machine = pkg.findMachine(machineId);
    const Recipe* recipe = pkg.findRecipe(recipeId);
    if (machine == nullptr || recipe == nullptr) {
        return initialParams;
    }
    const Profile* profile = pkg.findProfile(machine->profile);
    if (profile == nullptr) {
        return initialParams;
    }

    ResolvedGlobals defaultGlobals;
    if (globals == nullptr) {
        defaultGlobals = resolveProjectGlobals(pkg, {});
        globals = &defaultGlobals;
    }

    expr::EvalEnv env = expr::EvalEnv::withBase(pkg.base_eval_env);
    populateMachineAndRecipeEnv(*machine, *recipe, env);
    env.globals = globals->eval_values;

    const std::unordered_map<std::string, ParamValue> emptyStored;
    std::unordered_set<std::string> warnedGlobals;

    for (const std::string& pid : profile->params) {
        const ParameterDef* pdef = pkg.findParameter(pid);
        if (pdef == nullptr) {
            continue;
        }
        SingleParamResolution pres = resolveSingleParamOrGlobal(
            pkg, *pdef, false, recipe, emptyStored,
            *globals, warnedGlobals, env, machine->name, recipe->id);
        if (pres.status == EvalStatus::OK || pres.status == EvalStatus::WARNING) {
            initialParams[pid] = pres.resolved_param;
            env.params[pid] = pres.eval_value;
        } else {
            ParamValue fallbackParam;
            expr::EvalValue fallbackEval;
            bindHiddenDefault(pkg, *pdef, fallbackParam, fallbackEval);
            initialParams[pid] = fallbackParam;
            env.params[pid] = fallbackEval;
        }
    }

    return initialParams;
}

NodeEval evaluateNode(
    const GamePackage& pkg,
    std::string_view machineId,
    std::string_view recipeId,
    const std::unordered_map<std::string, ParamValue>& nodeParams,
    std::string_view nodeLabel) {
    ResolvedGlobals globals = resolveProjectGlobals(pkg, {});
    return evaluateNode(pkg, machineId, recipeId, nodeParams, globals, nodeLabel);
}

NodeEval evaluateNode(
    const GamePackage& pkg,
    std::string_view machineId,
    std::string_view recipeId,
    const std::unordered_map<std::string, ParamValue>& nodeParams,
    const ResolvedGlobals& globals,
    std::string_view nodeLabel) {
    NodeEval nodeEval;

    const Machine* machine = pkg.findMachine(machineId);
    const Recipe* recipe = pkg.findRecipe(recipeId);
    if (machine == nullptr) {
        nodeEval.status = EvalStatus::ERROR;
        nodeEval.messages.push_back(EvalMessage{
            EvalStatus::ERROR,
            "Unknown machine '" + std::string(machineId) + "'",
            "machine"
        });
        return nodeEval;
    }
    if (recipe == nullptr) {
        nodeEval.status = EvalStatus::ERROR;
        nodeEval.messages.push_back(EvalMessage{
            EvalStatus::ERROR,
            "Unknown recipe '" + std::string(recipeId) + "'",
            "recipe"
        });
        return nodeEval;
    }

    const Profile* profile = pkg.findProfile(machine->profile);
    if (profile == nullptr) {
        nodeEval.status = EvalStatus::ERROR;
        nodeEval.messages.push_back(EvalMessage{
            EvalStatus::ERROR,
            "Unknown profile '" + machine->profile + "' for machine '" + machine->id + "'",
            "profile"
        });
        return nodeEval;
    }

    const std::string effectiveNodeLabel = nodeLabel.empty() ? machine->name : std::string(nodeLabel);

    // Populate the stable port superset upfront (§0 Q2, §7.4)
    nodeEval.ports.reserve(recipe->in.size() + recipe->out.size() + profile->extra_ports.size());
    for (const auto& p : recipe->in) {
        nodeEval.ports.push_back(EvaluatedPort{
            p.slot_key,
            0,
            "in",
            p.res.value_or(""),
            false,
            0.0
        });
    }
    for (const auto& p : recipe->out) {
        nodeEval.ports.push_back(EvaluatedPort{
            p.slot_key,
            0,
            "out",
            p.res.value_or(""),
            false,
            0.0
        });
    }
    for (const auto& ep : profile->extra_ports) {
        nodeEval.ports.push_back(EvaluatedPort{
            ep.slot_key,
            0,
            ep.dir,
            ep.resource.value_or(""),
            false,
            0.0
        });
    }

    static const CompiledRecipeProfile kEmptyCrp;
    const CompiledRecipeProfile* crpPtr = nullptr;
    auto crpIt = recipe->compiled_by_profile.find(profile->id);
    if (crpIt != recipe->compiled_by_profile.end()) {
        crpPtr = &crpIt->second;
    } else if (std::find(recipe->compatible_profile_ids.begin(),
                         recipe->compatible_profile_ids.end(),
                         profile->id) != recipe->compatible_profile_ids.end()) {
        crpPtr = &kEmptyCrp;
    } else {
        nodeEval.status = EvalStatus::ERROR;
        nodeEval.messages.push_back(EvalMessage{
            EvalStatus::ERROR,
            "Machine '" + machine->id + "' (profile '" + profile->id +
                "') cannot run recipe '" + recipe->id + "'",
            "recipe"
        });
        lockAllPortsInactive(nodeEval);
        return nodeEval;
    }
    const CompiledRecipeProfile& crp = *crpPtr;

    expr::EvalEnv env = expr::EvalEnv::withBase(pkg.base_eval_env);
    populateMachineAndRecipeEnv(*machine, *recipe, env);
    env.globals = globals.eval_values;

    std::unordered_set<std::string> warnedGlobalsOnNode;

    auto failRuntimeError = [&](std::string_view errMsg, std::string source) -> NodeEval& {
        nodeEval.status = EvalStatus::ERROR;
        std::string formatted = expr::formatRuntimeError(
            effectiveNodeLabel, errMsg, source, recipe->id);
        nodeEval.messages.push_back(EvalMessage{
            EvalStatus::ERROR,
            std::move(formatted),
            std::move(source)
        });
        lockAllPortsInactive(nodeEval);
        return nodeEval;
    };

    auto evalCompiledExpr = [&](const expr::CompiledExpr& cexpr,
                                const std::string& source,
                                expr::EvalValue& outVal) -> bool {
        if (!propagateReferencedGlobalStatuses(
                cexpr, globals, warnedGlobalsOnNode, nodeEval.status, nodeEval.messages)) {
            lockAllPortsInactive(nodeEval);
            return false;
        }
        expr::EvalResult res = expr::evaluate(cexpr, env);
        if (!res.ok) {
            failRuntimeError(res.error, source);
            return false;
        }
        outVal = std::move(res.value);
        return true;
    };

    auto evalBoolOrExpr = [&](const BoolOrExpr& be,
                              bool defaultVal,
                              const std::string& source,
                              bool& outBool) -> bool {
        if (!be.is_present) {
            outBool = defaultVal;
            return true;
        }
        if (be.is_literal) {
            outBool = be.literal_value;
            return true;
        }
        expr::EvalValue v;
        if (!evalCompiledExpr(be.compiled_expr, source, v)) {
            return false;
        }
        outBool = v.asBool();
        return true;
    };

    // ========================================================================
    // Step 1: Resolve `param.*` sequentially in `profile.params` order (§4.5)
    // Evaluate every parameter so param_visible and param_ui are populated
    // for downstream UI widgets even when an earlier parameter blocks/errors.
    // ========================================================================
    bool step1Failed = false;
    std::unordered_set<std::string> failedParamIds;
    for (const std::string& pid : profile->params) {
        const ParameterDef* pdef = pkg.findParameter(pid);
        if (pdef == nullptr) {
            continue;
        }
        SingleParamResolution pres = resolveSingleParamOrGlobal(
            pkg, *pdef, false, recipe, nodeParams,
            globals, warnedGlobalsOnNode, env, effectiveNodeLabel, recipe->id,
            &failedParamIds);

        for (auto& m : pres.messages) {
            nodeEval.messages.push_back(std::move(m));
        }
        upgradeStatus(nodeEval.status, pres.status);

        nodeEval.param_visible[pid] = pres.visible;
        nodeEval.param_ui[pid] = std::move(pres.ui);

        if (pres.status == EvalStatus::BLOCKED ||
            pres.status == EvalStatus::ERROR ||
            pres.deferred_by_failed_param) {
            failedParamIds.insert(pid);
            step1Failed = true;
            continue;
        }

        nodeEval.resolved_params[pid] = pres.resolved_param;
        nodeEval.resolved_param_eval_values[pid] = pres.eval_value;
        env.params[pid] = std::move(pres.eval_value);
    }

    if (step1Failed) {
        lockAllPortsInactive(nodeEval);
        return nodeEval;
    }

    // ========================================================================
    // Step 2: Evaluate `let` values in topological dependency order (§4.5)
    // ========================================================================
    const auto& letOrder = crp.has_let_overrides
        ? crp.let_evaluation_order
        : profile->let_evaluation_order;
    const auto& compiledLets = crp.has_let_overrides
        ? crp.compiled_lets
        : profile->compiled_lets;

    for (const std::string& lname : letOrder) {
        const expr::CompiledExpr& lexpr = compiledLets.at(lname);
        std::string src = crp.has_let_overrides && recipe->overrides.let.count(lname)
            ? ("recipes/" + recipe->id + "/overrides/let/" + lname)
            : ("profiles/" + profile->id + "/let/" + lname);
        expr::EvalValue lval;
        if (!evalCompiledExpr(lexpr, src, lval)) {
            return nodeEval;
        }
        env.lets[lname] = lval;
        nodeEval.resolved_lets[lname] = std::move(lval);
    }

    // ========================================================================
    // Step 3: Evaluate `requires` in order (§4.5)
    // ========================================================================
    for (size_t i = 0; i < profile->requires_rules.size(); ++i) {
        const RequireRule& req = profile->requires_rules[i];
        std::string src = "profiles/" + profile->id + "/requires/" + std::to_string(i);
        expr::EvalValue rval;
        if (!evalCompiledExpr(req.compiled_expr, src, rval)) {
            return nodeEval;
        }
        if (!rval.asBool()) {
            nodeEval.status = EvalStatus::BLOCKED;
            nodeEval.messages.push_back(EvalMessage{
                EvalStatus::BLOCKED,
                req.message,
                std::move(src)
            });
            lockAllPortsInactive(nodeEval);
            return nodeEval;
        }
    }

    for (size_t i = 0; i < crp.extra_requires.size(); ++i) {
        const RequireRule& req = crp.extra_requires[i];
        std::string src = "recipes/" + recipe->id + "/overrides/requires/" + std::to_string(i);
        expr::EvalValue rval;
        if (!evalCompiledExpr(req.compiled_expr, src, rval)) {
            return nodeEval;
        }
        if (!rval.asBool()) {
            nodeEval.status = EvalStatus::BLOCKED;
            nodeEval.messages.push_back(EvalMessage{
                EvalStatus::BLOCKED,
                req.message,
                std::move(src)
            });
            lockAllPortsInactive(nodeEval);
            return nodeEval;
        }
    }

    // ========================================================================
    // Step 4: Evaluate `craft_time` (§4.5)
    // ========================================================================
    {
        const expr::CompiledExpr& ctExpr = crp.craft_time_override.has_value()
            ? *crp.craft_time_override
            : profile->compiled_craft_time;
        std::string ctSrc = crp.craft_time_override.has_value()
            ? ("recipes/" + recipe->id + "/overrides/craft_time")
            : ("profiles/" + profile->id + "/craft_time");

        expr::EvalValue ctVal;
        if (!evalCompiledExpr(ctExpr, ctSrc, ctVal)) {
            return nodeEval;
        }
        double ct = ctVal.asNumber();
        if (!std::isfinite(ct) || ct <= 0.0) {
            std::ostringstream oss;
            oss << "craft_time evaluated to " << ct << " s (must be > 0)";
            return failRuntimeError(oss.str(), std::move(ctSrc));
        }
        ct = expr::normalizeZero(ct);
        nodeEval.craft_time_s = ct;
        env.craft_time = ct;
    }

    // ========================================================================
    // Step 5: Evaluate recipe ports in slot order (§4.5)
    // ========================================================================
    auto evaluateRecipePortGroup = [&](const std::vector<RecipePort>& rports,
                                       const std::vector<CompiledRecipePort>& cports,
                                       size_t portSliceOffset) -> bool {
        static const CompiledRecipePort kEmptyCompiledPort;
        for (size_t i = 0; i < rports.size(); ++i) {
            const RecipePort& p = rports[i];
            const CompiledRecipePort& cp = (i < cports.size()) ? cports[i] : kEmptyCompiledPort;
            EvaluatedPort& evalPort = nodeEval.ports[portSliceOffset + i];
            const bool isIn = (p.dir == "in");
            const std::string portPrefix = "recipes/" + recipe->id + "/" + p.dir + "/" + std::to_string(i);

            bindRecipePortToEnv(p, env.port);

            // Determine effective `enabled` (port override -> dir override -> port_enabled override -> profile dir -> profile port_enabled)
            const BoolOrExpr* effEnabled = nullptr;
            std::string enabledSrc = "profiles/" + profile->id + "/port_enabled";
            if (cp.compiled_enabled.is_present) {
                effEnabled = &cp.compiled_enabled;
                enabledSrc = portPrefix + "/enabled";
            } else if (isIn && crp.input_enabled_override.is_present) {
                effEnabled = &crp.input_enabled_override;
                enabledSrc = "recipes/" + recipe->id + "/overrides/input_enabled";
            } else if (!isIn && crp.output_enabled_override.is_present) {
                effEnabled = &crp.output_enabled_override;
                enabledSrc = "recipes/" + recipe->id + "/overrides/output_enabled";
            } else if (crp.port_enabled_override.is_present) {
                effEnabled = &crp.port_enabled_override;
                enabledSrc = "recipes/" + recipe->id + "/overrides/port_enabled";
            } else if (isIn && profile->input_enabled.is_present) {
                effEnabled = &profile->input_enabled;
                enabledSrc = "profiles/" + profile->id + "/input_enabled";
            } else if (!isIn && profile->output_enabled.is_present) {
                effEnabled = &profile->output_enabled;
                enabledSrc = "profiles/" + profile->id + "/output_enabled";
            } else if (profile->port_enabled.is_present) {
                effEnabled = &profile->port_enabled;
                enabledSrc = "profiles/" + profile->id + "/port_enabled";
            }

            const bool enabledRefsPortResource =
                (effEnabled != nullptr && !effEnabled->is_literal &&
                 effEnabled->compiled_expr.references_port_resource);

            bool portEnabled = true;
            if (!enabledRefsPortResource && effEnabled != nullptr) {
                if (!evalBoolOrExpr(*effEnabled, true, enabledSrc, portEnabled)) {
                    env.port = expr::PortEvalInfo{};
                    return false;
                }
                if (!portEnabled) {
                    evalPort.active = false;
                    evalPort.amount_per_craft = 0.0;
                    continue;
                }
            }

            // Resolve port resource (`res`, `resource_param` falling back to `res` if null, or `resource_expr`)
            std::string resolvedRes;
            if (p.resource_param.has_value()) {
                auto pit = env.params.find(*p.resource_param);
                if (pit != env.params.end() && pit->second.isResource() &&
                    pit->second.asResource().id.has_value() &&
                    !pit->second.asResource().id->empty()) {
                    resolvedRes = *pit->second.asResource().id;
                } else if (p.res.has_value()) {
                    resolvedRes = *p.res;
                }
            } else if (cp.has_resource_expr) {
                expr::EvalValue rval;
                if (!evalCompiledExpr(cp.compiled_resource_expr, portPrefix + "/resource_expr", rval)) {
                    env.port = expr::PortEvalInfo{};
                    return false;
                }
                if (rval.isString()) {
                    resolvedRes = rval.asString();
                } else if (rval.isResource() && rval.asResource().id.has_value()) {
                    resolvedRes = *rval.asResource().id;
                }
            } else if (p.res.has_value()) {
                resolvedRes = *p.res;
            }

            if (resolvedRes.empty()) {
                evalPort.resource.clear();
                evalPort.active = false;
                evalPort.amount_per_craft = 0.0;
                continue;
            }

            if (pkg.findResource(resolvedRes) == nullptr) {
                env.port = expr::PortEvalInfo{};
                failRuntimeError(
                    "resolved resource '" + resolvedRes + "' missing from loaded data",
                    portPrefix);
                return false;
            }

            evalPort.resource = resolvedRes;
            env.port.resource = resolvedRes;

            if (enabledRefsPortResource && effEnabled != nullptr) {
                if (!evalBoolOrExpr(*effEnabled, true, enabledSrc, portEnabled)) {
                    env.port = expr::PortEvalInfo{};
                    return false;
                }
                if (!portEnabled) {
                    evalPort.active = false;
                    evalPort.amount_per_craft = 0.0;
                    continue;
                }
            }

            // Evaluate effective `amount`
            const expr::CompiledExpr* effAmount = nullptr;
            std::string amountSrc;
            if (cp.has_amount_expr) {
                effAmount = &cp.compiled_amount_expr;
                amountSrc = portPrefix + "/amount_expr";
            } else if (isIn && crp.input_amount_override.has_value()) {
                effAmount = &(*crp.input_amount_override);
                amountSrc = "recipes/" + recipe->id + "/overrides/input_amount";
            } else if (!isIn && crp.output_amount_override.has_value()) {
                effAmount = &(*crp.output_amount_override);
                amountSrc = "recipes/" + recipe->id + "/overrides/output_amount";
            } else if (isIn) {
                effAmount = &profile->compiled_input_amount;
                amountSrc = "profiles/" + profile->id + "/input_amount";
            } else {
                effAmount = &profile->compiled_output_amount;
                amountSrc = "profiles/" + profile->id + "/output_amount";
            }

            expr::EvalValue amtVal;
            if (!evalCompiledExpr(*effAmount, amountSrc, amtVal)) {
                env.port = expr::PortEvalInfo{};
                return false;
            }
            double amt = amtVal.asNumber();
            if (!std::isfinite(amt) || amt < -1e-9) {
                env.port = expr::PortEvalInfo{};
                std::ostringstream oss;
                oss << "port amount evaluated to " << amt << " (must be >= 0)";
                failRuntimeError(oss.str(), std::move(amountSrc));
                return false;
            }
            if (amt <= 1e-9) {
                evalPort.amount_per_craft = 0.0;
                evalPort.active = false;
            } else {
                evalPort.amount_per_craft = expr::normalizeZero(amt);
                evalPort.active = true;
            }
        }
        env.port = expr::PortEvalInfo{};
        return true;
    };

    if (!evaluateRecipePortGroup(recipe->in, crp.in_ports, 0)) {
        return nodeEval;
    }
    if (!evaluateRecipePortGroup(recipe->out, crp.out_ports, recipe->in.size())) {
        return nodeEval;
    }

    // ========================================================================
    // Step 6: Evaluate `extra_ports` in declaration order (§4.5)
    // ========================================================================
    const size_t extraPortOffset = recipe->in.size() + recipe->out.size();
    for (size_t i = 0; i < profile->extra_ports.size(); ++i) {
        const ExtraPortDef& ep = profile->extra_ports[i];
        EvaluatedPort& evalPort = nodeEval.ports[extraPortOffset + i];
        const std::string epPrefix = "profiles/" + profile->id + "/extra_ports/" + ep.id;

        bool epEnabled = true;
        if (!evalBoolOrExpr(ep.enabled, true, epPrefix + "/enabled", epEnabled)) {
            return nodeEval;
        }
        if (!epEnabled) {
            evalPort.active = false;
            evalPort.amount_per_craft = 0.0;
            continue;
        }

        std::string resolvedRes;
        if (ep.resource.has_value()) {
            resolvedRes = *ep.resource;
        } else if (ep.resource_param.has_value()) {
            auto pit = env.params.find(*ep.resource_param);
            if (pit != env.params.end() && pit->second.isResource() &&
                pit->second.asResource().id.has_value()) {
                resolvedRes = *pit->second.asResource().id;
            }
        } else if (ep.resource_expr.has_value()) {
            expr::EvalValue rval;
            if (!evalCompiledExpr(ep.compiled_resource_expr, epPrefix + "/resource_expr", rval)) {
                return nodeEval;
            }
            if (rval.isString()) {
                resolvedRes = rval.asString();
            } else if (rval.isResource() && rval.asResource().id.has_value()) {
                resolvedRes = *rval.asResource().id;
            }
        }

        if (resolvedRes.empty()) {
            evalPort.resource.clear();
            evalPort.active = false;
            evalPort.amount_per_craft = 0.0;
            continue;
        }

        if (pkg.findResource(resolvedRes) == nullptr) {
            return failRuntimeError(
                "resolved resource '" + resolvedRes + "' missing from loaded data",
                epPrefix);
        }

        evalPort.resource = resolvedRes;

        expr::EvalValue amtVal;
        if (!evalCompiledExpr(ep.compiled_amount, epPrefix + "/amount", amtVal)) {
            return nodeEval;
        }
        double amt = amtVal.asNumber();
        if (!std::isfinite(amt) || amt < -1e-9) {
            std::ostringstream oss;
            oss << "extra_port amount evaluated to " << amt << " (must be >= 0)";
            return failRuntimeError(oss.str(), epPrefix + "/amount");
        }
        if (amt <= 1e-9) {
            evalPort.amount_per_craft = 0.0;
            evalPort.active = false;
        } else {
            evalPort.amount_per_craft = expr::normalizeZero(amt);
            evalPort.active = true;
        }
    }

    // ========================================================================
    // Step 7: Evaluate pre-solve metrics (§4.5, §6.2)
    // ========================================================================
    std::vector<std::string> metricIds = profile->metric_order;
    for (const std::string& mid : crp.metric_override_order) {
        if (std::find(metricIds.begin(), metricIds.end(), mid) == metricIds.end()) {
            metricIds.push_back(mid);
        }
    }

    nodeEval.metric_coeffs.reserve(metricIds.size());
    for (const std::string& mid : metricIds) {
        const bool isOverridden = (crp.metric_overrides.find(mid) != crp.metric_overrides.end());
        const ProfileMetricEntry& mentry = isOverridden
            ? crp.metric_overrides.at(mid)
            : profile->metrics.at(mid);
        const std::string mPrefix = isOverridden
            ? ("recipes/" + recipe->id + "/overrides/metrics/" + mid)
            : ("profiles/" + profile->id + "/metrics/" + mid);

        bool mEnabled = true;
        if (!evalBoolOrExpr(mentry.enabled, true, mPrefix + "/enabled", mEnabled)) {
            return nodeEval;
        }

        if (!mEnabled) {
            nodeEval.metric_coeffs.push_back(EvaluatedMetricCoeff{mid, false, mentry.form, 0.0});
            continue;
        }

        double coeff = 0.0;
        if (mentry.form == MetricFormKind::PerMachine || mentry.form == MetricFormKind::PerCraft) {
            expr::EvalValue cval;
            if (!evalCompiledExpr(mentry.compiled_expr, mPrefix, cval)) {
                return nodeEval;
            }
            coeff = expr::normalizeZero(cval.asNumber());
        }

        nodeEval.metric_coeffs.push_back(EvaluatedMetricCoeff{mid, true, mentry.form, coeff});
    }

    return nodeEval;
}

NodeMetricsResult evaluateNodeMetrics(
    const GamePackage& pkg,
    std::string_view machineId,
    std::string_view recipeId,
    const NodeEval& nodeEval,
    double solvedMachines,
    double solvedCraftsPerSec,
    const ResolvedGlobals& globals,
    std::string_view nodeLabel) {
    NodeMetricsResult result;
    result.node_status = nodeEval.status;
    result.metrics.reserve(nodeEval.metric_coeffs.size());

    if (nodeEval.status == EvalStatus::BLOCKED || nodeEval.status == EvalStatus::ERROR) {
        for (const auto& mc : nodeEval.metric_coeffs) {
            result.metrics.push_back(EvaluatedNodeMetric{
                mc.metric_id,
                false,
                EvalStatus::OK,
                0.0,
                {}
            });
        }
        return result;
    }

    const Machine* machine = pkg.findMachine(machineId);
    const Recipe* recipe = pkg.findRecipe(recipeId);
    const Profile* profile = (machine != nullptr) ? pkg.findProfile(machine->profile) : nullptr;
    const CompiledRecipeProfile* crp = nullptr;
    if (recipe != nullptr && profile != nullptr) {
        auto it = recipe->compiled_by_profile.find(profile->id);
        if (it != recipe->compiled_by_profile.end()) {
            crp = &it->second;
        }
    }

    const std::string effectiveNodeLabel = !nodeLabel.empty()
        ? std::string(nodeLabel)
        : (machine != nullptr ? machine->name : std::string(machineId));

    // Lazily constructed post-solve EvalEnv when at least one `value` metric is enabled
    bool envInitialized = false;
    expr::EvalEnv env;
    ResolvedGlobals fallbackGlobals;
    const ResolvedGlobals* activeGlobals = &globals;

    auto ensurePostSolveEnv = [&]() {
        if (envInitialized) return;
        envInitialized = true;
        env.base = &pkg.base_eval_env;
        if (machine != nullptr && recipe != nullptr) {
            populateMachineAndRecipeEnv(*machine, *recipe, env);
        }
        const bool callerOmittedGlobals =
            globals.eval_values.empty() &&
            globals.status_by_global.empty() &&
            globals.visible.empty() &&
            globals.param_ui.empty() &&
            globals.resolved_values.empty() &&
            globals.messages_by_global.empty();
        if (callerOmittedGlobals && !pkg.globals.empty()) {
            fallbackGlobals = resolveProjectGlobals(pkg, {});
            activeGlobals = &fallbackGlobals;
        }
        env.globals = activeGlobals->eval_values;
        env.params = nodeEval.resolved_param_eval_values;
        env.lets = nodeEval.resolved_lets;
        env.craft_time = nodeEval.craft_time_s;
        env.node.machines = expr::normalizeZero(solvedMachines);
        env.node.crafts = expr::normalizeZero(solvedCraftsPerSec);
    };

    std::unordered_set<std::string> warnedGlobals;

    for (const auto& mc : nodeEval.metric_coeffs) {
        if (!mc.enabled) {
            result.metrics.push_back(EvaluatedNodeMetric{
                mc.metric_id,
                false,
                EvalStatus::OK,
                0.0,
                {}
            });
            continue;
        }

        if (mc.form == MetricFormKind::PerMachine) {
            double val = expr::normalizeZero(mc.coeff * solvedMachines);
            if (!std::isfinite(val)) {
                std::string src = "metrics/" + mc.metric_id;
                std::string formatted = expr::formatRuntimeError(
                    effectiveNodeLabel, "non-finite per_machine metric result", src, recipeId);
                result.metrics.push_back(EvaluatedNodeMetric{
                    mc.metric_id, true, EvalStatus::ERROR, 0.0, formatted
                });
                result.messages.push_back(EvalMessage{EvalStatus::ERROR, std::move(formatted), std::move(src)});
            } else {
                result.metrics.push_back(EvaluatedNodeMetric{
                    mc.metric_id, true, EvalStatus::OK, val, {}
                });
            }
            continue;
        }

        if (mc.form == MetricFormKind::PerCraft) {
            double val = expr::normalizeZero(mc.coeff * solvedCraftsPerSec);
            if (!std::isfinite(val)) {
                std::string src = "metrics/" + mc.metric_id;
                std::string formatted = expr::formatRuntimeError(
                    effectiveNodeLabel, "non-finite per_craft metric result", src, recipeId);
                result.metrics.push_back(EvaluatedNodeMetric{
                    mc.metric_id, true, EvalStatus::ERROR, 0.0, formatted
                });
                result.messages.push_back(EvalMessage{EvalStatus::ERROR, std::move(formatted), std::move(src)});
            } else {
                result.metrics.push_back(EvaluatedNodeMetric{
                    mc.metric_id, true, EvalStatus::OK, val, {}
                });
            }
            continue;
        }

        // Post-solve `value` metric (§6.2, §7.6)
        ensurePostSolveEnv();

        const ProfileMetricEntry* mentry = nullptr;
        std::string mSrc = "metrics/" + mc.metric_id;
        if (crp != nullptr && crp->metric_overrides.count(mc.metric_id)) {
            mentry = &crp->metric_overrides.at(mc.metric_id);
            mSrc = "recipes/" + std::string(recipeId) + "/overrides/metrics/" + mc.metric_id;
        } else if (profile != nullptr && profile->metrics.count(mc.metric_id)) {
            mentry = &profile->metrics.at(mc.metric_id);
            mSrc = "profiles/" + profile->id + "/metrics/" + mc.metric_id;
        }

        if (mentry == nullptr || !mentry->compiled_expr.isValid()) {
            std::string formatted = expr::formatRuntimeError(
                effectiveNodeLabel, "missing compiled expression for post-solve metric", mSrc, recipeId);
            result.metrics.push_back(EvaluatedNodeMetric{
                mc.metric_id, true, EvalStatus::ERROR, 0.0, formatted
            });
            result.messages.push_back(EvalMessage{EvalStatus::ERROR, std::move(formatted), std::move(mSrc)});
            continue;
        }

        EvalStatus metricGlobalStatus = EvalStatus::OK;
        std::vector<EvalMessage> metricGlobalMsgs;
        if (!propagateReferencedGlobalStatuses(
                mentry->compiled_expr, *activeGlobals, warnedGlobals,
                metricGlobalStatus, metricGlobalMsgs)) {
            std::string errText = metricGlobalMsgs.empty()
                ? "referenced global failed"
                : metricGlobalMsgs.front().text;
            result.metrics.push_back(EvaluatedNodeMetric{
                mc.metric_id, true, EvalStatus::ERROR, 0.0, errText
            });
            for (auto& gm : metricGlobalMsgs) {
                result.messages.push_back(std::move(gm));
            }
            continue;
        }
        if (metricGlobalStatus == EvalStatus::WARNING) {
            upgradeStatus(result.node_status, EvalStatus::WARNING);
            for (auto& gm : metricGlobalMsgs) {
                result.messages.push_back(std::move(gm));
            }
        }

        expr::EvalResult eres = expr::evaluate(mentry->compiled_expr, env);
        if (!eres.ok || !std::isfinite(eres.value.asNumber())) {
            std::string formatted = expr::formatRuntimeError(
                effectiveNodeLabel,
                eres.ok ? "non-finite metric value" : eres.error,
                mSrc,
                recipeId);
            result.metrics.push_back(EvaluatedNodeMetric{
                mc.metric_id, true, EvalStatus::ERROR, 0.0, formatted
            });
            result.messages.push_back(EvalMessage{
                EvalStatus::ERROR,
                std::move(formatted),
                std::move(mSrc)
            });
            continue;
        }

        result.metrics.push_back(EvaluatedNodeMetric{
            mc.metric_id,
            true,
            EvalStatus::OK,
            expr::normalizeZero(eres.value.asNumber()),
            {}
        });
    }

    return result;
}

std::vector<MetricTotal> aggregateMetricTotals(
    const GamePackage& pkg,
    std::span<const NodeMetricsResult> nodeResults) {
    std::vector<MetricTotal> totals;
    totals.reserve(pkg.metrics.size());

    for (const MetricDef& mdef : pkg.metrics) {
        if (mdef.aggregate == MetricAggregate::None) {
            continue;
        }

        MetricTotal tot;
        tot.metric_id = mdef.id;
        tot.aggregate = mdef.aggregate;
        tot.split_sign = (mdef.aggregate == MetricAggregate::Sum && mdef.split_sign);
        tot.has_value = false;

        for (const NodeMetricsResult& nr : nodeResults) {
            if (nr.node_status != EvalStatus::OK && nr.node_status != EvalStatus::WARNING) {
                continue;
            }
            const EvaluatedNodeMetric* nm = nr.findMetric(mdef.id);
            if (nm == nullptr || !nm->enabled || nm->status != EvalStatus::OK) {
                continue;
            }
            double v = expr::normalizeZero(nm->value);
            if (!std::isfinite(v)) {
                continue;
            }

            ++tot.contributing_nodes;
            switch (mdef.aggregate) {
                case MetricAggregate::Sum: {
                    tot.value = expr::normalizeZero(tot.value + v);
                    if (tot.split_sign) {
                        if (v >= 0.0) {
                            tot.positive_sum = expr::normalizeZero(tot.positive_sum + v);
                        } else {
                            tot.negative_sum = expr::normalizeZero(tot.negative_sum + v);
                        }
                        tot.net_sum = expr::normalizeZero(tot.positive_sum + tot.negative_sum);
                    }
                    tot.has_value = true;
                    break;
                }
                case MetricAggregate::Min: {
                    if (!tot.has_value || v < tot.value) {
                        tot.value = v;
                        tot.has_value = true;
                    }
                    break;
                }
                case MetricAggregate::Max: {
                    if (!tot.has_value || v > tot.value) {
                        tot.value = v;
                        tot.has_value = true;
                    }
                    break;
                }
                case MetricAggregate::None:
                    break;
            }
        }

        totals.push_back(std::move(tot));
    }

    return totals;
}

EntityVisibility evaluateEntityVisibility(
    const GamePackage& pkg,
    const ResolvedGlobals& globals,
    uint64_t revision) {
    EntityVisibility vis;
    vis.revision = revision;
    if (!pkg.has_entity_visibility) {
        vis.all_visible = true;
        return vis;
    }

    vis.all_visible = false;
    vis.machine_visible.assign(pkg.machines.size(), 1);
    vis.recipe_visible.assign(pkg.recipes.size(), 1);

    expr::EvalEnv env = expr::EvalEnv::withBase(pkg.base_eval_env);
    env.globals = globals.eval_values;

    // 1. Evaluate machine visibility: profile.visible_if && machine.visible_if
    for (size_t mi = 0; mi < pkg.machines.size(); ++mi) {
        const Machine& mach = pkg.machines[mi];
        const Profile* prof = pkg.findProfile(mach.profile);
        const bool hasProfVis = (prof != nullptr && prof->visible_if.is_present);
        const bool hasMachVis = mach.visible_if.is_present;
        if (!hasProfVis && !hasMachVis) {
            continue;
        }
        if ((hasProfVis && prof->visible_if.is_literal && !prof->visible_if.literal_value) ||
            (hasMachVis && mach.visible_if.is_literal && !mach.visible_if.literal_value)) {
            vis.machine_visible[mi] = 0;
            continue;
        }
        const bool needsExpr =
            (hasProfVis && !prof->visible_if.is_literal) ||
            (hasMachVis && !mach.visible_if.is_literal);
        if (needsExpr) {
            populateMachineEnv(mach, env);
        }
        bool ok = true;
        if (hasProfVis && !evalVisibilityBoolExpr(prof->visible_if, globals, env)) {
            ok = false;
        }
        if (ok && hasMachVis && !evalVisibilityBoolExpr(mach.visible_if, globals, env)) {
            ok = false;
        }
        vis.machine_visible[mi] = ok ? 1 : 0;
    }

    // 2. Evaluate recipe visibility:
    // recipe.visible_if && exists compatible machine M with machine_visible[M] && profile(M).recipe_visible_if(R)
    std::vector<std::pair<const Profile*, bool>> profileVisMemo;
    for (size_t ri = 0; ri < pkg.recipes.size(); ++ri) {
        const Recipe& rec = pkg.recipes[ri];
        bool recipeEnvPopulated = false;

        if (rec.visible_if.is_present) {
            if (rec.visible_if.is_literal) {
                if (!rec.visible_if.literal_value) {
                    vis.recipe_visible[ri] = 0;
                    continue;
                }
            } else {
                populateRecipeEnv(rec, env);
                recipeEnvPopulated = true;
                if (!evalVisibilityBoolExpr(rec.visible_if, globals, env)) {
                    vis.recipe_visible[ri] = 0;
                    continue;
                }
            }
        }

        if (rec.compatible_machine_ids.empty()) {
            vis.recipe_visible[ri] = 1;
            continue;
        }

        bool anyCompatibleVisible = false;
        profileVisMemo.clear();
        for (const std::string& mid : rec.compatible_machine_ids) {
            auto mit = pkg.machine_index.find(mid);
            if (mit == pkg.machine_index.end()) {
                continue;
            }
            const size_t mi = mit->second;
            if (!vis.machine_visible[mi]) {
                continue;
            }
            const Profile* prof = pkg.findProfile(pkg.machines[mi].profile);
            if (prof == nullptr || !prof->recipe_visible_if.is_present) {
                anyCompatibleVisible = true;
                break;
            }
            if (prof->recipe_visible_if.is_literal) {
                if (prof->recipe_visible_if.literal_value) {
                    anyCompatibleVisible = true;
                    break;
                }
                continue;
            }

            bool foundMemo = false;
            bool memoVal = false;
            for (const auto& [pptr, val] : profileVisMemo) {
                if (pptr == prof) {
                    foundMemo = true;
                    memoVal = val;
                    break;
                }
            }
            if (!foundMemo) {
                if (!recipeEnvPopulated) {
                    populateRecipeEnv(rec, env);
                    recipeEnvPopulated = true;
                }
                memoVal = evalVisibilityBoolExpr(prof->recipe_visible_if, globals, env);
                profileVisMemo.emplace_back(prof, memoVal);
            }
            if (memoVal) {
                anyCompatibleVisible = true;
                break;
            }
        }
        vis.recipe_visible[ri] = anyCompatibleVisible ? 1 : 0;
    }

    return vis;
}

bool isMachineVisibleForRecipe(
    const GamePackage& pkg,
    const EntityVisibility& visibility,
    const ResolvedGlobals& globals,
    std::string_view machineId,
    std::string_view recipeId) {
    if (visibility.all_visible) {
        return true;
    }
    auto mit = pkg.machine_index.find(std::string(machineId));
    if (mit == pkg.machine_index.end()) {
        return false;
    }
    if (!visibility.isMachineVisible(mit->second)) {
        return false;
    }
    const Profile* prof = pkg.findProfile(pkg.machines[mit->second].profile);
    if (prof == nullptr || !prof->recipe_visible_if.is_present) {
        return true;
    }
    if (prof->recipe_visible_if.is_literal) {
        return prof->recipe_visible_if.literal_value;
    }
    const Recipe* rec = pkg.findRecipe(recipeId);
    if (rec == nullptr) {
        return true;
    }
    expr::EvalEnv env = expr::EvalEnv::withBase(pkg.base_eval_env);
    env.globals = globals.eval_values;
    populateRecipeEnv(*rec, env);
    return evalVisibilityBoolExpr(prof->recipe_visible_if, globals, env);
}

// ============================================================================
// UI Core Extension Evaluation Helpers (ADD-3 §1, §3, §4)
// ============================================================================

namespace {

bool isParamVisibleInEval(const NodeEval& nodeEval, const std::string& paramId) {
    auto it = nodeEval.param_visible.find(paramId);
    return (it == nodeEval.param_visible.end()) ? true : it->second;
}

// Safely formats a double with an author-provided printf format string containing
// at most one float/int conversion specifier and optional literal prefix/suffix/%% escapes.
std::string formatScalarNumberSafe(double value, std::string_view fmt) {
    value = expr::normalizeZero(value);
    if (!std::isfinite(value)) {
        return {};
    }
    if (fmt.empty()) {
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%.3g", value);
        return std::string(buf);
    }

    size_t specCount = 0;
    size_t specEnd = std::string_view::npos;
    char specChar = '\0';
    bool valid = true;

    for (size_t i = 0; i < fmt.size(); ++i) {
        if (fmt[i] != '%') {
            continue;
        }
        if (i + 1 < fmt.size() && fmt[i + 1] == '%') {
            ++i;
            continue;
        }
        ++specCount;
        if (specCount > 1) {
            valid = false;
            break;
        }
        size_t j = i + 1;
        // Optional flags
        while (j < fmt.size() &&
               (fmt[j] == '-' || fmt[j] == '+' || fmt[j] == ' ' || fmt[j] == '#' || fmt[j] == '0')) {
            ++j;
        }
        // Optional width
        while (j < fmt.size() && std::isdigit(static_cast<unsigned char>(fmt[j]))) {
            ++j;
        }
        // Optional precision
        if (j < fmt.size() && fmt[j] == '.') {
            ++j;
            while (j < fmt.size() && std::isdigit(static_cast<unsigned char>(fmt[j]))) {
                ++j;
            }
        }
        if (j >= fmt.size()) {
            valid = false;
            break;
        }
        char conv = fmt[j];
        if (conv == 'f' || conv == 'F' || conv == 'e' || conv == 'E' ||
            conv == 'g' || conv == 'G' || conv == 'd' || conv == 'i') {
            specChar = conv;
            specEnd = j + 1;
            i = j;
        } else {
            valid = false;
            break;
        }
    }

    char buf[256];
    if (!valid || specCount == 0) {
        std::snprintf(buf, sizeof(buf), "%.3g", value);
        return std::string(buf);
    }

    if (specChar == 'd' || specChar == 'i') {
        std::string safeFmt;
        safeFmt.reserve(fmt.size() + 2);
        safeFmt.append(fmt.substr(0, specEnd - 1));
        safeFmt.append("ll");
        safeFmt.push_back(specChar);
        safeFmt.append(fmt.substr(specEnd));
        const long long rounded = std::llround(value);
        std::snprintf(buf, sizeof(buf), safeFmt.c_str(), rounded);
        return std::string(buf);
    }

    std::string fmtStr(fmt);
    std::snprintf(buf, sizeof(buf), fmtStr.c_str(), value);
    return std::string(buf);
}

std::string formatDisplayEvalValue(const expr::EvalValue& val, std::string_view fmt) {
    if (val.isString()) {
        return val.asString();
    }
    if (val.isBool()) {
        return val.asBool() ? "true" : "false";
    }
    if (val.isNumber()) {
        return formatScalarNumberSafe(val.asNumber(), fmt);
    }
    return {};
}

const ResolvedGlobals& resolveEffectiveGlobals(
    const GamePackage& pkg,
    const ResolvedGlobals& globals,
    ResolvedGlobals& fallbackStorage) {
    const bool callerOmittedGlobals =
        globals.eval_values.empty() &&
        globals.status_by_global.empty() &&
        globals.visible.empty() &&
        globals.param_ui.empty() &&
        globals.resolved_values.empty() &&
        globals.messages_by_global.empty();
    if (callerOmittedGlobals && !pkg.globals.empty()) {
        fallbackStorage = resolveProjectGlobals(pkg, {});
        return fallbackStorage;
    }
    return globals;
}

bool evalBoolGuardFailClosed(
    const BoolOrExpr& be,
    const ResolvedGlobals& globals,
    const expr::EvalEnv& env) {
    if (!be.is_present) {
        return true;
    }
    if (be.is_literal) {
        return be.literal_value;
    }
    if (!be.compiled_expr.isValid()) {
        return false;
    }
    for (const std::string& gid : be.compiled_expr.referenced_globals) {
        auto stIt = globals.status_by_global.find(gid);
        if (stIt != globals.status_by_global.end() &&
            (stIt->second == EvalStatus::ERROR || stIt->second == EvalStatus::BLOCKED)) {
            return false;
        }
    }
    expr::EvalResult res = expr::evaluate(be.compiled_expr, env);
    return res.ok && res.value.isBool() && res.value.asBool();
}

} // namespace

ResolvedNodeIcon resolveNodeIcon(
    const GamePackage& pkg,
    std::string_view machineId,
    const NodeEval& nodeEval,
    std::string_view recipeId,
    const ResolvedGlobals* globals) {
    ResolvedNodeIcon out;
    const Machine* machine = pkg.findMachine(machineId);
    if (machine == nullptr) {
        out.icon_id = std::string(machineId);
        return out;
    }

    out.icon_id = machine->id;

    if (auto iconParam = pkg.effectiveMachineIconParam(*machine)) {
        if (isParamVisibleInEval(nodeEval, *iconParam)) {
            auto pit = nodeEval.resolved_params.find(*iconParam);
            if (pit != nodeEval.resolved_params.end() &&
                pit->second.isString() &&
                !pit->second.asString().empty()) {
                out.icon_id = machine->id + "_" + pit->second.asString();
                out.fallback_icon_id = machine->id;
            }
        }
    }

    const auto& badgeDefs = pkg.effectiveMachineIconBadges(*machine);
    if (!badgeDefs.empty()) {
        const bool evalOkForExprs =
            (nodeEval.status == EvalStatus::OK || nodeEval.status == EvalStatus::WARNING);
        const Recipe* recipe = recipeId.empty() ? nullptr : pkg.findRecipe(recipeId);
        bool envReady = false;
        expr::EvalEnv env;
        ResolvedGlobals fallbackGlobals;
        const ResolvedGlobals* activeGlobals = globals;

        auto ensureEnv = [&]() {
            if (envReady) {
                return;
            }
            envReady = true;
            if (globals != nullptr) {
                activeGlobals = &resolveEffectiveGlobals(pkg, *globals, fallbackGlobals);
            } else {
                fallbackGlobals = resolveProjectGlobals(pkg);
                activeGlobals = &fallbackGlobals;
            }
            env.base = &pkg.base_eval_env;
            populateMachineEnv(*machine, env);
            if (recipe != nullptr) {
                populateRecipeEnv(*recipe, env);
            }
            env.globals = activeGlobals->eval_values;
            env.params = nodeEval.resolved_param_eval_values;
            env.lets = nodeEval.resolved_lets;
            env.craft_time = nodeEval.craft_time_s;
        };

        for (const auto& badgeDef : badgeDefs) {
            if (badgeDef.visible_if.is_present) {
                if (badgeDef.visible_if.is_literal) {
                    if (!badgeDef.visible_if.literal_value) {
                        continue;
                    }
                } else {
                    if (!evalOkForExprs) {
                        continue;
                    }
                    ensureEnv();
                    if (!evalBoolGuardFailClosed(badgeDef.visible_if, *activeGlobals, env)) {
                        continue;
                    }
                }
            }
            if (!isParamVisibleInEval(nodeEval, badgeDef.param)) {
                continue;
            }
            auto pit = nodeEval.resolved_params.find(badgeDef.param);
            const ParameterDef* pdef = pkg.findParameter(badgeDef.param);
            if (pit != nodeEval.resolved_params.end() &&
                pit->second.isString() &&
                !pit->second.asString().empty() &&
                pdef != nullptr &&
                pdef->type == ParameterType::Enum) {
                const OptionSet* oset = pkg.findOptionSet(pdef->option_set);
                const OptionDef* opt = (oset != nullptr) ? oset->findOption(pit->second.asString()) : nullptr;
                if (opt != nullptr) {
                    ResolvedIconBadge rb;
                    rb.position = badgeDef.position;
                    rb.param_id = badgeDef.param;
                    rb.option_set = oset->id;
                    rb.option_key = opt->key;
                    rb.label = opt->effectiveBadgeLabel();
                    rb.color = opt->badge_color;
                    rb.tooltip = opt->tooltip;
                    rb.icon_only = badgeDef.icon_only;
                    out.badges.push_back(std::move(rb));
                }
            }
        }

        if (!out.badges.empty()) {
            const auto& first = out.badges.front();
            out.has_badge = true;
            out.badge_position = first.position;
            out.badge_option_set = first.option_set;
            out.badge_option_key = first.option_key;
            out.badge_label = first.label;
            out.badge_color = first.color;
        }
    }

    return out;
}

EvaluatedNodeView evaluateNodeView(
    const GamePackage& pkg,
    std::string_view machineId,
    std::string_view recipeId,
    const NodeEval& nodeEval,
    const NodeMetricsResult* metricsResult,
    double solvedMachines,
    double solvedCraftsPerSec,
    const ResolvedGlobals& globals) {
    EvaluatedNodeView out;
    const Machine* machine = pkg.findMachine(machineId);
    const Recipe* recipe = pkg.findRecipe(recipeId);
    const Profile* profile = (machine != nullptr) ? pkg.findProfile(machine->profile) : nullptr;
    if (profile == nullptr) {
        return out;
    }

    auto appendFallbackRows = [&]() {
        for (const std::string& pid : profile->params) {
            const ParameterDef* pdef = pkg.findParameter(pid);
            if (pdef != nullptr &&
                pdef->ui.placement == UiPlacement::Body &&
                isParamVisibleInEval(nodeEval, pid)) {
                EvaluatedNodeViewRow row;
                row.kind = NodeViewRowKind::Param;
                row.id = pid;
                row.label = pdef->label;
                row.visible = true;
                out.rows.push_back(std::move(row));
            }
        }

        for (const auto& mc : nodeEval.metric_coeffs) {
            if (!mc.enabled) {
                continue;
            }
            const MetricDef* mdef = pkg.findMetric(mc.metric_id);
            if (mdef == nullptr) {
                continue;
            }
            const bool inBody = std::find(
                mdef->display.begin(), mdef->display.end(),
                MetricDisplayLocation::Body) != mdef->display.end();
            if (!inBody) {
                continue;
            }
            if (metricsResult != nullptr) {
                const EvaluatedNodeMetric* nm = metricsResult->findMetric(mc.metric_id);
                if (nm == nullptr || !nm->enabled) {
                    continue;
                }
            }
            EvaluatedNodeViewRow row;
            row.kind = NodeViewRowKind::Metric;
            row.id = mc.metric_id;
            row.label = mdef->label;
            row.visible = true;
            out.rows.push_back(std::move(row));
        }

        if (recipe != nullptr && !recipe->setup.empty()) {
            EvaluatedNodeViewRow row;
            row.kind = NodeViewRowKind::Setup;
            row.visible = true;
            out.rows.push_back(std::move(row));
        }
    };

    // Built-in backward-compatible fallback when profile omits node_view (ADD-3 §3).
    if (!profile->node_view.has_header_badges && !profile->node_view.has_rows) {
        out.using_fallback = true;
        appendFallbackRows();
        return out;
    }

    out.using_fallback = false;
    const bool evalOkForExprs =
        (nodeEval.status == EvalStatus::OK || nodeEval.status == EvalStatus::WARNING);

    bool envReady = false;
    expr::EvalEnv env;
    ResolvedGlobals fallbackGlobals;
    const ResolvedGlobals* activeGlobals = &globals;

    auto ensureEnv = [&]() {
        if (envReady) {
            return;
        }
        envReady = true;
        activeGlobals = &resolveEffectiveGlobals(pkg, globals, fallbackGlobals);
        env.base = &pkg.base_eval_env;
        if (machine != nullptr) {
            populateMachineEnv(*machine, env);
        }
        if (recipe != nullptr) {
            populateRecipeEnv(*recipe, env);
        }
        env.globals = activeGlobals->eval_values;
        env.params = nodeEval.resolved_param_eval_values;
        env.lets = nodeEval.resolved_lets;
        env.craft_time = nodeEval.craft_time_s;
        env.node.machines = expr::normalizeZero(solvedMachines);
        env.node.crafts = expr::normalizeZero(solvedCraftsPerSec);
    };

    auto evalVis = [&](const BoolOrExpr& vis) -> bool {
        if (!vis.is_present) return true;
        if (vis.is_literal) return vis.literal_value;
        if (!evalOkForExprs) return false;
        ensureEnv();
        return evalBoolGuardFailClosed(vis, *activeGlobals, env);
    };

    if (profile->node_view.has_header_badges) {
        for (const auto& bdef : profile->node_view.header_badges) {
            if (!evalVis(bdef.visible_if)) {
                continue;
            }
            EvaluatedNodeViewBadge badge;
            badge.kind = bdef.kind;
            badge.icon_kind = bdef.icon_kind;
            badge.icon_id = bdef.icon_id;
            badge.tooltip = bdef.tooltip;
            badge.visible = true;

            if (bdef.kind == NodeViewBadgeKind::Param) {
                badge.param_id = bdef.param_id;
                if (!isParamVisibleInEval(nodeEval, bdef.param_id)) {
                    continue;
                }
                auto pit = nodeEval.resolved_params.find(bdef.param_id);
                const ParameterDef* pdef = pkg.findParameter(bdef.param_id);
                if (pit == nodeEval.resolved_params.end() || pit->second.isNull() || pdef == nullptr) {
                    continue;
                }
                if (pdef->type == ParameterType::Enum && pit->second.isString()) {
                    const OptionSet* oset = pkg.findOptionSet(pdef->option_set);
                    const OptionDef* opt = (oset != nullptr) ? oset->findOption(pit->second.asString()) : nullptr;
                    if (opt != nullptr) {
                        badge.option_set = oset->id;
                        badge.option_key = opt->key;
                        badge.text = opt->effectiveBadgeLabel();
                        badge.color = bdef.color.empty() ? opt->badge_color : bdef.color;
                    } else {
                        badge.text = pit->second.asString();
                        badge.color = bdef.color;
                    }
                } else if (pdef->type == ParameterType::ResourceChoice && pit->second.isString()) {
                    const Resource* res = pkg.findResource(pit->second.asString());
                    badge.text = (res != nullptr) ? res->name : pit->second.asString();
                    badge.color = bdef.color;
                } else if (pit->second.isNumber()) {
                    badge.text = formatScalarNumberSafe(
                        pit->second.asNumber(),
                        pdef->ui.format.empty()
                            ? (pdef->type == ParameterType::Int ? std::string_view("%.0f") : std::string_view("%.4g"))
                            : std::string_view(pdef->ui.format));
                    if (pdef->ui.format.empty() && !pdef->unit.empty()) {
                        badge.text += pdef->unit;
                    }
                    badge.color = bdef.color;
                } else if (pit->second.isBool()) {
                    badge.text = pit->second.asBool() ? "true" : "false";
                    badge.color = bdef.color;
                } else if (pit->second.isSlots()) {
                    size_t filled = 0;
                    for (const auto& s : pit->second.asSlots()) {
                        if (s.has_value()) ++filled;
                    }
                    badge.text = std::to_string(filled) + "/" + std::to_string(pit->second.asSlots().size());
                    badge.color = bdef.color;
                }
                out.header_badges.push_back(std::move(badge));
            } else if (bdef.kind == NodeViewBadgeKind::Setup) {
                if (recipe == nullptr || recipe->setup.empty()) {
                    continue;
                }
                out.header_badges.push_back(std::move(badge));
            } else { // Kind::Expr
                if (!evalOkForExprs || !bdef.compiled_expr.isValid()) {
                    continue;
                }
                ensureEnv();
                bool globalFailed = false;
                for (const std::string& gid : bdef.compiled_expr.referenced_globals) {
                    auto stIt = activeGlobals->status_by_global.find(gid);
                    if (stIt != activeGlobals->status_by_global.end() &&
                        (stIt->second == EvalStatus::ERROR || stIt->second == EvalStatus::BLOCKED)) {
                        globalFailed = true;
                        break;
                    }
                }
                if (globalFailed) {
                    continue;
                }
                expr::EvalResult eres = expr::evaluate(bdef.compiled_expr, env);
                if (!eres.ok) {
                    continue;
                }
                badge.text = formatDisplayEvalValue(eres.value, bdef.format);
                badge.color = bdef.color;
                if (!badge.text.empty() || badge.icon_kind != BadgeIconRefKind::None) {
                    out.header_badges.push_back(std::move(badge));
                }
            }
        }
    }

    if (!profile->node_view.has_rows) {
        appendFallbackRows();
        return out;
    }

    for (const auto& rdef : profile->node_view.rows) {
        if (!evalVis(rdef.visible_if)) {
            continue;
        }
        EvaluatedNodeViewRow row;
        row.kind = rdef.kind;
        row.id = rdef.id;
        row.label = rdef.label;
        row.visible = true;

        if (rdef.kind == NodeViewRowKind::Param) {
            if (!isParamVisibleInEval(nodeEval, rdef.id)) {
                continue;
            }
            if (row.label.empty()) {
                if (const ParameterDef* pdef = pkg.findParameter(rdef.id)) {
                    row.label = pdef->label;
                }
            }
            out.rows.push_back(std::move(row));
        } else if (rdef.kind == NodeViewRowKind::Metric) {
            const EvaluatedMetricCoeff* mc = nodeEval.findMetric(rdef.id);
            if (mc == nullptr || !mc->enabled) {
                continue;
            }
            if (metricsResult != nullptr) {
                const EvaluatedNodeMetric* nm = metricsResult->findMetric(rdef.id);
                if (nm == nullptr || !nm->enabled) {
                    continue;
                }
            }
            if (row.label.empty()) {
                if (const MetricDef* mdef = pkg.findMetric(rdef.id)) {
                    row.label = mdef->label;
                }
            }
            out.rows.push_back(std::move(row));
        } else if (rdef.kind == NodeViewRowKind::Setup) {
            if (recipe == nullptr || recipe->setup.empty()) {
                continue;
            }
            out.rows.push_back(std::move(row));
        } else { // Kind::Text
            if (!evalOkForExprs || !rdef.compiled_expr.isValid()) {
                continue;
            }
            ensureEnv();
            bool globalFailed = false;
            for (const std::string& gid : rdef.compiled_expr.referenced_globals) {
                auto stIt = activeGlobals->status_by_global.find(gid);
                if (stIt != activeGlobals->status_by_global.end() &&
                    (stIt->second == EvalStatus::ERROR || stIt->second == EvalStatus::BLOCKED)) {
                    globalFailed = true;
                    break;
                }
            }
            if (globalFailed) {
                continue;
            }
            expr::EvalResult eres = expr::evaluate(rdef.compiled_expr, env);
            if (!eres.ok) {
                continue;
            }
            row.text = formatDisplayEvalValue(eres.value, rdef.format);
            out.rows.push_back(std::move(row));
        }
    }

    return out;
}

bool evaluateRecipePickerTabMatch(
    const GamePackage& pkg,
    const RecipePickerCustomTab& tab,
    const Recipe& recipe,
    const ResolvedGlobals& globals) {
    if (!tab.compiled_match.isValid()) {
        return false;
    }
    ResolvedGlobals fallbackGlobals;
    const ResolvedGlobals& activeGlobals = resolveEffectiveGlobals(pkg, globals, fallbackGlobals);
    for (const std::string& gid : tab.compiled_match.referenced_globals) {
        auto stIt = activeGlobals.status_by_global.find(gid);
        if (stIt != activeGlobals.status_by_global.end() &&
            (stIt->second == EvalStatus::ERROR || stIt->second == EvalStatus::BLOCKED)) {
            return false;
        }
    }
    expr::EvalEnv env = expr::EvalEnv::withBase(pkg.base_eval_env);
    env.globals = activeGlobals.eval_values;
    populateRecipeEnv(recipe, env);
    expr::EvalResult res = expr::evaluate(tab.compiled_match, env);
    return res.ok && res.value.isBool() && res.value.asBool();
}

bool evaluateRecipePickerEnumFilter(
    const GamePackage& pkg,
    const RecipePickerFilterDef& filter,
    const Recipe& recipe,
    std::string_view optionKey,
    const ResolvedGlobals& globals) {
    if (filter.type != RecipePickerFilterType::Enum || !filter.compiled_match.isValid()) {
        return true;
    }
    if (optionKey.empty()) {
        return true;
    }
    ResolvedGlobals fallbackGlobals;
    const ResolvedGlobals& activeGlobals = resolveEffectiveGlobals(pkg, globals, fallbackGlobals);
    for (const std::string& gid : filter.compiled_match.referenced_globals) {
        auto stIt = activeGlobals.status_by_global.find(gid);
        if (stIt != activeGlobals.status_by_global.end() &&
            (stIt->second == EvalStatus::ERROR || stIt->second == EvalStatus::BLOCKED)) {
            return true;
        }
    }
    expr::EvalEnv env = expr::EvalEnv::withBase(pkg.base_eval_env);
    env.globals = activeGlobals.eval_values;
    populateRecipeEnv(recipe, env);
    env.option_value = expr::EvalValue::option(filter.option_set, std::string(optionKey));
    expr::EvalResult res = expr::evaluate(filter.compiled_match, env);
    return res.ok && res.value.isBool() && res.value.asBool();
}

bool evaluateRecipePickerTristateFilter(
    const GamePackage& pkg,
    const RecipePickerFilterDef& filter,
    const Recipe& recipe,
    const ResolvedGlobals& globals) {
    if (filter.type != RecipePickerFilterType::Tristate || !filter.compiled_match.isValid()) {
        return false;
    }
    ResolvedGlobals fallbackGlobals;
    const ResolvedGlobals& activeGlobals = resolveEffectiveGlobals(pkg, globals, fallbackGlobals);
    for (const std::string& gid : filter.compiled_match.referenced_globals) {
        auto stIt = activeGlobals.status_by_global.find(gid);
        if (stIt != activeGlobals.status_by_global.end() &&
            (stIt->second == EvalStatus::ERROR || stIt->second == EvalStatus::BLOCKED)) {
            return false;
        }
    }
    expr::EvalEnv env = expr::EvalEnv::withBase(pkg.base_eval_env);
    env.globals = activeGlobals.eval_values;
    populateRecipeEnv(recipe, env);
    expr::EvalResult res = expr::evaluate(filter.compiled_match, env);
    return res.ok && res.value.isBool() && res.value.asBool();
}

std::optional<double> evaluateRecipePickerNumberExpr(
    const GamePackage& pkg,
    const expr::CompiledExpr& compiled,
    const Recipe& recipe,
    const ResolvedGlobals& globals) {
    if (!compiled.isValid()) {
        return std::nullopt;
    }
    ResolvedGlobals fallbackGlobals;
    const ResolvedGlobals& activeGlobals = resolveEffectiveGlobals(pkg, globals, fallbackGlobals);
    for (const std::string& gid : compiled.referenced_globals) {
        auto stIt = activeGlobals.status_by_global.find(gid);
        if (stIt != activeGlobals.status_by_global.end() &&
            (stIt->second == EvalStatus::ERROR || stIt->second == EvalStatus::BLOCKED)) {
            return std::nullopt;
        }
    }
    expr::EvalEnv env = expr::EvalEnv::withBase(pkg.base_eval_env);
    env.globals = activeGlobals.eval_values;
    populateRecipeEnv(recipe, env);
    expr::EvalResult res = expr::evaluate(compiled, env);
    if (!res.ok || !res.value.isNumber() || !std::isfinite(res.value.asNumber())) {
        return std::nullopt;
    }
    return expr::normalizeZero(res.value.asNumber());
}

std::vector<EvaluatedRecipeRowMeta> evaluateRecipePickerRowMeta(
    const GamePackage& pkg,
    const Recipe& recipe,
    const ResolvedGlobals& globals) {
    std::vector<EvaluatedRecipeRowMeta> out;
    if (!pkg.recipe_picker.is_present || pkg.recipe_picker.row_meta.empty()) {
        return out;
    }

    ResolvedGlobals fallbackGlobals;
    const ResolvedGlobals& activeGlobals = resolveEffectiveGlobals(pkg, globals, fallbackGlobals);
    expr::EvalEnv env = expr::EvalEnv::withBase(pkg.base_eval_env);
    env.globals = activeGlobals.eval_values;
    populateRecipeEnv(recipe, env);

    out.reserve(pkg.recipe_picker.row_meta.size());
    for (const auto& mdef : pkg.recipe_picker.row_meta) {
        if (!evalBoolGuardFailClosed(mdef.visible_if, activeGlobals, env)) {
            continue;
        }
        if (!mdef.compiled_expr.isValid()) {
            continue;
        }
        bool globalFailed = false;
        for (const std::string& gid : mdef.compiled_expr.referenced_globals) {
            auto stIt = activeGlobals.status_by_global.find(gid);
            if (stIt != activeGlobals.status_by_global.end() &&
                (stIt->second == EvalStatus::ERROR || stIt->second == EvalStatus::BLOCKED)) {
                globalFailed = true;
                break;
            }
        }
        if (globalFailed) {
            continue;
        }
        expr::EvalResult eres = expr::evaluate(mdef.compiled_expr, env);
        if (!eres.ok) {
            continue;
        }
        std::string text = formatDisplayEvalValue(eres.value, mdef.format);
        if (!text.empty()) {
            out.push_back(EvaluatedRecipeRowMeta{mdef.label, std::move(text), true});
        }
    }
    return out;
}

bool evaluatePanelNodeFilter(
    const GamePackage& pkg,
    const BoolOrExpr& filter,
    std::string_view machineId,
    std::string_view recipeId,
    const NodeEval* nodeEval,
    double solvedMachines,
    double solvedCraftsPerSec,
    const ResolvedGlobals& globals) {
    if (!filter.is_present) {
        return true;
    }
    if (filter.is_literal) {
        return filter.literal_value;
    }
    if (!filter.compiled_expr.isValid()) {
        return false;
    }

    ResolvedGlobals fallbackGlobals;
    const ResolvedGlobals& activeGlobals = resolveEffectiveGlobals(pkg, globals, fallbackGlobals);
    for (const std::string& gid : filter.compiled_expr.referenced_globals) {
        auto stIt = activeGlobals.status_by_global.find(gid);
        if (stIt != activeGlobals.status_by_global.end() &&
            (stIt->second == EvalStatus::ERROR || stIt->second == EvalStatus::BLOCKED)) {
            return false;
        }
    }

    expr::EvalEnv env = expr::EvalEnv::withBase(pkg.base_eval_env);
    env.cross_profile_safe_params = true;
    env.globals = activeGlobals.eval_values;
    if (const Machine* machine = pkg.findMachine(machineId)) {
        populateMachineEnv(*machine, env);
    }
    if (const Recipe* recipe = pkg.findRecipe(recipeId)) {
        populateRecipeEnv(*recipe, env);
    }
    if (nodeEval != nullptr) {
        env.params = nodeEval->resolved_param_eval_values;
    }
    env.node.machines = expr::normalizeZero(solvedMachines);
    env.node.crafts = expr::normalizeZero(solvedCraftsPerSec);

    expr::EvalResult res = expr::evaluate(filter.compiled_expr, env);
    return res.ok && res.value.isBool() && res.value.asBool();
}

bool evaluatePanelVisibility(
    const GamePackage& pkg,
    const BoolOrExpr& visibleIf,
    const ResolvedGlobals& globals) {
    if (!visibleIf.is_present) {
        return true;
    }
    if (visibleIf.is_literal) {
        return visibleIf.literal_value;
    }
    if (!visibleIf.compiled_expr.isValid()) {
        return false;
    }

    ResolvedGlobals fallbackGlobals;
    const ResolvedGlobals& activeGlobals = resolveEffectiveGlobals(pkg, globals, fallbackGlobals);
    for (const std::string& gid : visibleIf.compiled_expr.referenced_globals) {
        auto stIt = activeGlobals.status_by_global.find(gid);
        if (stIt != activeGlobals.status_by_global.end() &&
            (stIt->second == EvalStatus::ERROR || stIt->second == EvalStatus::BLOCKED)) {
            return false;
        }
    }

    expr::EvalEnv env = expr::EvalEnv::withBase(pkg.base_eval_env);
    env.globals = activeGlobals.eval_values;
    expr::EvalResult res = expr::evaluate(visibleIf.compiled_expr, env);
    return res.ok && res.value.isBool() && res.value.asBool();
}

} // namespace gamedata

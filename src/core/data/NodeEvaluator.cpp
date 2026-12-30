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
    env.machine.attrs_ptr = &machine.attrs;
}

void populateRecipeEnv(const Recipe& recipe, expr::EvalEnv& env) {
    env.recipe.id = recipe.id;
    env.recipe.time = recipe.time_seconds;
    env.recipe.time_raw = recipe.time_raw;
    env.recipe.input_items_total = recipe.input_items_total;
    env.recipe.input_fluids_total = recipe.input_fluids_total;
    env.recipe.output_items_total = recipe.output_items_total;
    env.recipe.output_fluids_total = recipe.output_fluids_total;
    env.recipe.attrs_ptr = &recipe.attrs;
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
    outPort.dir = p.dir;
    outPort.amount = p.amount;
    outPort.chance = p.chance;
    outPort.catalyst = p.catalyst;
    outPort.index = static_cast<double>(p.index);
    outPort.base_resource = p.res;
    outPort.resource = std::nullopt;
    outPort.attrs_ptr = &p.attrs;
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
    if (globals.all_ok || cexpr.referenced_globals.empty()) {
        return true;
    }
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
    const std::unordered_set<std::string>* failedParams = nullptr,
    bool collectUi = true) {
    SingleParamResolution out;
    const std::string& displayLabel = pdef.label.empty() ? pdef.id : pdef.label;

    auto makeSourcePrefix = [&]() -> std::string {
        return std::string(isGlobal ? "globals/" : "parameters/") + pdef.id;
    };

    auto addMsg = [&](EvalStatus sev, std::string text, std::string subField = {}) {
        upgradeStatus(out.status, sev);
        std::string src = makeSourcePrefix();
        if (!subField.empty()) {
            src.push_back('/');
            src.append(subField);
        }
        out.messages.push_back(EvalMessage{sev, std::move(text), std::move(src)});
    };

    auto addRuntimeError = [&](std::string errText, std::string subField) {
        std::string src = makeSourcePrefix();
        src.push_back('/');
        src.append(subField);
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
            bool allowedGlobalsChecked = false;

            auto isKnownOptionAllowed = [&](std::string_view key) -> bool {
                if (!pdef.allowed_if.is_present) {
                    return true;
                }
                if (pdef.allowed_if.is_literal) {
                    return pdef.allowed_if.literal_value;
                }
                if (!allowedGlobalsChecked) {
                    allowedGlobalsChecked = true;
                    if (!propagateReferencedGlobalStatuses(
                            pdef.allowed_if.compiled_expr, resolvedGlobalsSoFar,
                            warnedGlobals, out.status, out.messages)) {
                        fatalSubExpr = true;
                        return false;
                    }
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

            auto isOptionAllowed = [&](std::string_view key) -> bool {
                if (os == nullptr || os->findOption(key) == nullptr) {
                    return false;
                }
                return isKnownOptionAllowed(key);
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
                    if (isKnownOptionAllowed(opt.key)) {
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

            if (collectUi && os != nullptr && !collectAllowedUiKeys(
                    os->options,
                    pdef.allowed_if,
                    false,
                    [](const auto& opt) -> const std::string& { return opt.key; },
                    [&](std::string_view key) { return isKnownOptionAllowed(key); },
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
            bool allowedGlobalsChecked = false;

            auto isCandidateResourceAllowed = [&](std::string_view resId) -> bool {
                if (pkg.findResource(resId) == nullptr) {
                    return false;
                }
                if (!pdef.allowed_if.is_present) {
                    return true;
                }
                if (pdef.allowed_if.is_literal) {
                    return pdef.allowed_if.literal_value;
                }
                if (!allowedGlobalsChecked) {
                    allowedGlobalsChecked = true;
                    if (!propagateReferencedGlobalStatuses(
                            pdef.allowed_if.compiled_expr, resolvedGlobalsSoFar,
                            warnedGlobals, out.status, out.messages)) {
                        fatalSubExpr = true;
                        return false;
                    }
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

            auto isResourceAllowed = [&](std::string_view resId) -> bool {
                if (!pdef.hasCandidateResource(resId)) {
                    return false;
                }
                return isCandidateResourceAllowed(resId);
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
                    if (isCandidateResourceAllowed(cand)) {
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

            if (collectUi && !collectAllowedUiKeys(
                    pdef.candidate_resources,
                    pdef.allowed_if,
                    true,
                    [](const std::string& cand) -> const std::string& { return cand; },
                    [&](std::string_view resId) { return isCandidateResourceAllowed(resId); },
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
            bool allowedGlobalsChecked = false;

            auto isKnownSlotOptionAllowed = [&](std::string_view key) -> bool {
                if (!pdef.allowed_if.is_present) {
                    return true;
                }
                if (pdef.allowed_if.is_literal) {
                    return pdef.allowed_if.literal_value;
                }
                if (!allowedGlobalsChecked) {
                    allowedGlobalsChecked = true;
                    if (!propagateReferencedGlobalStatuses(
                            pdef.allowed_if.compiled_expr, resolvedGlobalsSoFar,
                            warnedGlobals, out.status, out.messages)) {
                        fatalSubExpr = true;
                        return false;
                    }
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

            auto isSlotOptionAllowed = [&](std::string_view key) -> bool {
                if (os == nullptr || os->findOption(key) == nullptr) {
                    return false;
                }
                return isKnownSlotOptionAllowed(key);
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

            if (collectUi && os != nullptr && !collectAllowedUiKeys(
                    os->options,
                    pdef.allowed_if,
                    false,
                    [](const auto& opt) -> const std::string& { return opt.key; },
                    [&](std::string_view key) { return isKnownSlotOptionAllowed(key); },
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
    const expr::PackEvalIndex* packIdx = pkg.base_eval_env.pack_index;
    result.all_ok = true;
    result.fast_values.assign(pkg.globals.size(), expr::FastVal::unset());
    result.status_by_index.assign(pkg.globals.size(), EvalStatus::OK);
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
        if (gres.status != EvalStatus::OK) {
            result.all_ok = false;
        }
        if (packIdx != nullptr) {
            auto git = packIdx->global_index.find(gid);
            if (git != packIdx->global_index.end() &&
                static_cast<size_t>(git->second) < result.status_by_index.size()) {
                result.status_by_index[static_cast<size_t>(git->second)] = gres.status;
            }
        }
        if (!gres.messages.empty()) {
            result.messages_by_global[gid] = std::move(gres.messages);
        }
        if (gres.status == EvalStatus::OK || gres.status == EvalStatus::WARNING) {
            result.resolved_values[gid] = gres.resolved_param;
            result.eval_values[gid] = gres.eval_value;
            env.globals[gid] = gres.eval_value;
            if (packIdx != nullptr) {
                auto git = packIdx->global_index.find(gid);
                if (git != packIdx->global_index.end() &&
                    static_cast<size_t>(git->second) < result.fast_values.size()) {
                    const auto& ev = gres.eval_value;
                    if (ev.isNumber()) {
                        result.fast_values[static_cast<size_t>(git->second)] = expr::FastVal::number(ev.asNumber());
                    } else if (ev.isBool()) {
                        result.fast_values[static_cast<size_t>(git->second)] = expr::FastVal::boolean(ev.asBool());
                    } else if (ev.isOption()) {
                        const auto& ov = ev.asOption();
                        int32_t setIdx = gdef->option_set_idx;
                        int32_t optIdx = -1;
                        if (setIdx >= 0 && ov.key.has_value()) {
                            auto oit = packIdx->option_sets[static_cast<size_t>(setIdx)].key_to_opt_idx.find(*ov.key);
                            if (oit != packIdx->option_sets[static_cast<size_t>(setIdx)].key_to_opt_idx.end()) {
                                optIdx = oit->second;
                            }
                        }
                        result.fast_values[static_cast<size_t>(git->second)] =
                            expr::FastVal::indexedOption(setIdx, optIdx);
                    } else if (ev.isResource()) {
                        const auto& rv = ev.asResource();
                        int32_t resIdx = -1;
                        if (rv.id.has_value()) {
                            auto rit = packIdx->resource_id_index.find(*rv.id);
                            if (rit != packIdx->resource_id_index.end()) {
                                resIdx = rit->second;
                            }
                        }
                        result.fast_values[static_cast<size_t>(git->second)] =
                            expr::FastVal::indexedResource(resIdx);
                    } else if (ev.isString()) {
                        result.fast_values[static_cast<size_t>(git->second)] =
                            expr::FastVal::stringPtr(&result.eval_values[gid].asString());
                    } else {
                        result.fast_values[static_cast<size_t>(git->second)] =
                            expr::FastVal::boxedPtr(&result.eval_values[gid]);
                    }
                }
            }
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
    env.globals_ptr = &globals->eval_values;

    const std::unordered_map<std::string, ParamValue> emptyStored;
    std::unordered_set<std::string> warnedGlobals;

    for (const std::string& pid : profile->params) {
        const ParameterDef* pdef = pkg.findParameter(pid);
        if (pdef == nullptr) {
            continue;
        }
        SingleParamResolution pres = resolveSingleParamOrGlobal(
            pkg, *pdef, false, recipe, emptyStored,
            *globals, warnedGlobals, env, machine->name, recipe->id, nullptr, false);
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
    std::string_view nodeLabel,
    bool collectUi,
    bool linearMetricsOnly,
    bool collectPostSolveCache) {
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

    return evaluateNode(
        pkg, *machine, *recipe, *profile, nodeParams, globals, nodeLabel,
        collectUi, linearMetricsOnly, collectPostSolveCache);
}

NodeEval evaluateNode(
    const GamePackage& pkg,
    const Machine& machineRef,
    const Recipe& recipeRef,
    const Profile& profileRef,
    const std::unordered_map<std::string, ParamValue>& nodeParams,
    const ResolvedGlobals& globals,
    std::string_view nodeLabel,
    bool collectUi,
    bool linearMetricsOnly,
    bool collectPostSolveCache) {
    NodeEval nodeEval;
    const Machine* machine = &machineRef;
    const Recipe* recipe = &recipeRef;
    const Profile* profile = &profileRef;

    const std::string_view effectiveNodeLabel =
        nodeLabel.empty() ? std::string_view(machine->name) : nodeLabel;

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
    if (!recipe->compiled_by_profile.empty()) {
        auto crpIt = recipe->compiled_by_profile.find(profile->id);
        if (crpIt != recipe->compiled_by_profile.end()) {
            crpPtr = &crpIt->second;
        }
    }
    if (crpPtr == nullptr) {
        if (std::find(recipe->compatible_profile_ids.begin(),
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
    }
    const CompiledRecipeProfile& crp = *crpPtr;

    expr::EvalEnv env = expr::EvalEnv::withBase(pkg.base_eval_env);
    populateMachineAndRecipeEnv(*machine, *recipe, env);
    env.globals_ptr = &globals.eval_values;
    if (!globals.fast_values.empty()) {
        env.globals_fast = globals.fast_values.data();
        env.globals_fast_count = globals.fast_values.size();
    }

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
                                auto&& makeSource,
                                expr::EvalValue& outVal) -> bool {
        if (!propagateReferencedGlobalStatuses(
                cexpr, globals, warnedGlobalsOnNode, nodeEval.status, nodeEval.messages)) {
            lockAllPortsInactive(nodeEval);
            return false;
        }
        expr::EvalResult res = expr::evaluate(cexpr, env);
        if (!res.ok) {
            failRuntimeError(res.error, makeSource());
            return false;
        }
        outVal = std::move(res.value);
        return true;
    };

    auto evalBoolOrExpr = [&](const BoolOrExpr& be,
                              bool defaultVal,
                              auto&& makeSource,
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
        if (!evalCompiledExpr(be.compiled_expr, makeSource, v)) {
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
    const size_t paramCount = profile->params.size();
    env.params.reserve(paramCount);
    nodeEval.resolved_params.reserve(paramCount);
    nodeEval.param_visible.reserve(paramCount);
    if (collectUi) {
        nodeEval.param_ui.reserve(paramCount);
    }
    if (collectPostSolveCache) {
        nodeEval.resolved_param_eval_values.reserve(paramCount);
    }

    bool step1Failed = false;
    std::unordered_set<std::string> failedParamIds;
    const bool usePreIdxParams = (profile->resolved_param_indices.size() == paramCount);
    for (size_t pi = 0; pi < paramCount; ++pi) {
        const std::string& pid = profile->params[pi];
        const ParameterDef* pdef = usePreIdxParams
            ? (profile->resolved_param_indices[pi] < pkg.parameters.size()
                   ? &pkg.parameters[profile->resolved_param_indices[pi]]
                   : nullptr)
            : pkg.findParameter(pid);
        if (pdef == nullptr) {
            continue;
        }
        SingleParamResolution pres = resolveSingleParamOrGlobal(
            pkg, *pdef, false, recipe, nodeParams,
            globals, warnedGlobalsOnNode, env, effectiveNodeLabel, recipe->id,
            &failedParamIds, collectUi);

        for (auto& m : pres.messages) {
            nodeEval.messages.push_back(std::move(m));
        }
        upgradeStatus(nodeEval.status, pres.status);

        nodeEval.param_visible[pid] = pres.visible;
        if (collectUi) {
            nodeEval.param_ui[pid] = std::move(pres.ui);
        }

        if (pres.status == EvalStatus::BLOCKED ||
            pres.status == EvalStatus::ERROR ||
            pres.deferred_by_failed_param) {
            failedParamIds.insert(pid);
            step1Failed = true;
            continue;
        }

        nodeEval.resolved_params[pid] = std::move(pres.resolved_param);
        if (collectPostSolveCache) {
            nodeEval.resolved_param_eval_values[pid] = pres.eval_value;
        }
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

    env.lets.reserve(letOrder.size());
    if (collectPostSolveCache) {
        nodeEval.resolved_lets.reserve(letOrder.size());
    }

    const bool usePreIdxLets =
        !crp.has_let_overrides &&
        profile->ordered_compiled_lets.size() == letOrder.size();
    for (size_t li = 0; li < letOrder.size(); ++li) {
        const std::string& lname = letOrder[li];
        const expr::CompiledExpr& lexpr =
            (usePreIdxLets && profile->ordered_compiled_lets[li] != nullptr)
                ? *profile->ordered_compiled_lets[li]
                : compiledLets.at(lname);
        auto makeLetSrc = [&]() -> std::string {
            return crp.has_let_overrides && recipe->overrides.let.count(lname)
                ? ("recipes/" + recipe->id + "/overrides/let/" + lname)
                : ("profiles/" + profile->id + "/let/" + lname);
        };
        expr::EvalValue lval;
        if (!evalCompiledExpr(lexpr, makeLetSrc, lval)) {
            return nodeEval;
        }
        if (collectPostSolveCache) {
            nodeEval.resolved_lets[lname] = lval;
        }
        env.lets[lname] = std::move(lval);
    }

    // ========================================================================
    // Step 3: Evaluate `requires` in order (§4.5)
    // ========================================================================
    for (size_t i = 0; i < profile->requires_rules.size(); ++i) {
        const RequireRule& req = profile->requires_rules[i];
        auto makeReqSrc = [&]() -> std::string {
            return "profiles/" + profile->id + "/requires/" + std::to_string(i);
        };
        expr::EvalValue rval;
        if (!evalCompiledExpr(req.compiled_expr, makeReqSrc, rval)) {
            return nodeEval;
        }
        if (!rval.asBool()) {
            nodeEval.status = EvalStatus::BLOCKED;
            nodeEval.messages.push_back(EvalMessage{
                EvalStatus::BLOCKED,
                req.message,
                makeReqSrc()
            });
            lockAllPortsInactive(nodeEval);
            return nodeEval;
        }
    }

    for (size_t i = 0; i < crp.extra_requires.size(); ++i) {
        const RequireRule& req = crp.extra_requires[i];
        auto makeReqSrc = [&]() -> std::string {
            return "recipes/" + recipe->id + "/overrides/requires/" + std::to_string(i);
        };
        expr::EvalValue rval;
        if (!evalCompiledExpr(req.compiled_expr, makeReqSrc, rval)) {
            return nodeEval;
        }
        if (!rval.asBool()) {
            nodeEval.status = EvalStatus::BLOCKED;
            nodeEval.messages.push_back(EvalMessage{
                EvalStatus::BLOCKED,
                req.message,
                makeReqSrc()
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
        auto makeCtSrc = [&]() -> std::string {
            return crp.craft_time_override.has_value()
                ? ("recipes/" + recipe->id + "/overrides/craft_time")
                : ("profiles/" + profile->id + "/craft_time");
        };

        expr::EvalValue ctVal;
        if (!evalCompiledExpr(ctExpr, makeCtSrc, ctVal)) {
            return nodeEval;
        }
        double ct = ctVal.asNumber();
        if (!std::isfinite(ct) || ct <= 0.0) {
            std::ostringstream oss;
            oss << "craft_time evaluated to " << ct << " s (must be > 0)";
            return failRuntimeError(oss.str(), makeCtSrc());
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
            auto makePortPrefix = [&]() -> std::string {
                return "recipes/" + recipe->id + "/" + p.dir + "/" + std::to_string(i);
            };

            bindRecipePortToEnv(p, env.port);

            // Determine effective `enabled` (port override -> dir override -> port_enabled override -> profile dir -> profile port_enabled)
            const BoolOrExpr* effEnabled = nullptr;
            int enabledSrcKind = 0; // 0: profile/port_enabled, 1: port, 2: rec/in, 3: rec/out, 4: rec/port, 5: prof/in, 6: prof/out
            if (cp.compiled_enabled.is_present) {
                effEnabled = &cp.compiled_enabled;
                enabledSrcKind = 1;
            } else if (isIn && crp.input_enabled_override.is_present) {
                effEnabled = &crp.input_enabled_override;
                enabledSrcKind = 2;
            } else if (!isIn && crp.output_enabled_override.is_present) {
                effEnabled = &crp.output_enabled_override;
                enabledSrcKind = 3;
            } else if (crp.port_enabled_override.is_present) {
                effEnabled = &crp.port_enabled_override;
                enabledSrcKind = 4;
            } else if (isIn && profile->input_enabled.is_present) {
                effEnabled = &profile->input_enabled;
                enabledSrcKind = 5;
            } else if (!isIn && profile->output_enabled.is_present) {
                effEnabled = &profile->output_enabled;
                enabledSrcKind = 6;
            } else if (profile->port_enabled.is_present) {
                effEnabled = &profile->port_enabled;
                enabledSrcKind = 0;
            }
            auto makeEnabledSrc = [&]() -> std::string {
                switch (enabledSrcKind) {
                    case 1: return makePortPrefix() + "/enabled";
                    case 2: return "recipes/" + recipe->id + "/overrides/input_enabled";
                    case 3: return "recipes/" + recipe->id + "/overrides/output_enabled";
                    case 4: return "recipes/" + recipe->id + "/overrides/port_enabled";
                    case 5: return "profiles/" + profile->id + "/input_enabled";
                    case 6: return "profiles/" + profile->id + "/output_enabled";
                    default: return "profiles/" + profile->id + "/port_enabled";
                }
            };

            const bool enabledRefsPortResource =
                (effEnabled != nullptr && !effEnabled->is_literal &&
                 effEnabled->compiled_expr.references_port_resource);

            bool portEnabled = true;
            if (!enabledRefsPortResource && effEnabled != nullptr) {
                if (!evalBoolOrExpr(*effEnabled, true, makeEnabledSrc, portEnabled)) {
                    env.port.attrs_ptr = nullptr;
                    return false;
                }
                if (!portEnabled) {
                    evalPort.active = false;
                    evalPort.amount_per_craft = 0.0;
                    continue;
                }
            }

            // Resolve port resource (`res`, `resource_param` falling back to `res` if null, or `resource_expr`)
            std::string_view resolvedResView;
            std::string dynamicRes;
            bool isDynamicRes = false;
            if (p.resource_param.has_value()) {
                isDynamicRes = true;
                auto pit = env.params.find(*p.resource_param);
                if (pit != env.params.end() && pit->second.isResource() &&
                    pit->second.asResource().id.has_value() &&
                    !pit->second.asResource().id->empty()) {
                    dynamicRes = *pit->second.asResource().id;
                    resolvedResView = dynamicRes;
                } else if (p.res.has_value()) {
                    resolvedResView = *p.res;
                }
            } else if (cp.has_resource_expr) {
                isDynamicRes = true;
                auto makeResExprSrc = [&]() -> std::string {
                    return makePortPrefix() + "/resource_expr";
                };
                expr::EvalValue rval;
                if (!evalCompiledExpr(cp.compiled_resource_expr, makeResExprSrc, rval)) {
                    env.port.attrs_ptr = nullptr;
                    return false;
                }
                if (rval.isString()) {
                    dynamicRes = rval.asString();
                    resolvedResView = dynamicRes;
                } else if (rval.isResource() && rval.asResource().id.has_value()) {
                    dynamicRes = *rval.asResource().id;
                    resolvedResView = dynamicRes;
                }
            } else if (p.res.has_value()) {
                resolvedResView = *p.res;
            }

            if (resolvedResView.empty()) {
                evalPort.resource.clear();
                evalPort.active = false;
                evalPort.amount_per_craft = 0.0;
                continue;
            }

            if (!isDynamicRes && p.resolved_res_idx >= 0) {
                // Static resource already validated at Stage 9
            } else if (pkg.findResource(resolvedResView) == nullptr) {
                env.port.attrs_ptr = nullptr;
                failRuntimeError(
                    "resolved resource '" + std::string(resolvedResView) + "' missing from loaded data",
                    makePortPrefix());
                return false;
            }

            if (isDynamicRes) {
                evalPort.resource.assign(resolvedResView.data(), resolvedResView.size());
            }
            if (enabledRefsPortResource ||
                (cp.has_amount_expr || (isIn ? crp.input_amount_override.has_value() : crp.output_amount_override.has_value())
                     ? true
                     : (isIn ? profile->compiled_input_amount.references_port_resource
                             : profile->compiled_output_amount.references_port_resource))) {
                env.port.resource.emplace(resolvedResView);
            }

            if (enabledRefsPortResource && effEnabled != nullptr) {
                if (!evalBoolOrExpr(*effEnabled, true, makeEnabledSrc, portEnabled)) {
                    env.port.attrs_ptr = nullptr;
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
            int amountSrcKind = 0; // 0: prof/in, 1: port, 2: rec/in, 3: rec/out, 4: prof/out
            if (cp.has_amount_expr) {
                effAmount = &cp.compiled_amount_expr;
                amountSrcKind = 1;
            } else if (isIn && crp.input_amount_override.has_value()) {
                effAmount = &(*crp.input_amount_override);
                amountSrcKind = 2;
            } else if (!isIn && crp.output_amount_override.has_value()) {
                effAmount = &(*crp.output_amount_override);
                amountSrcKind = 3;
            } else if (isIn) {
                effAmount = &profile->compiled_input_amount;
                amountSrcKind = 0;
            } else {
                effAmount = &profile->compiled_output_amount;
                amountSrcKind = 4;
            }
            auto makeAmountSrc = [&]() -> std::string {
                switch (amountSrcKind) {
                    case 1: return makePortPrefix() + "/amount_expr";
                    case 2: return "recipes/" + recipe->id + "/overrides/input_amount";
                    case 3: return "recipes/" + recipe->id + "/overrides/output_amount";
                    case 4: return "profiles/" + profile->id + "/output_amount";
                    default: return "profiles/" + profile->id + "/input_amount";
                }
            };

            expr::EvalValue amtVal;
            if (!evalCompiledExpr(*effAmount, makeAmountSrc, amtVal)) {
                env.port.attrs_ptr = nullptr;
                return false;
            }
            double amt = amtVal.asNumber();
            if (!std::isfinite(amt) || amt < -1e-9) {
                env.port.attrs_ptr = nullptr;
                std::ostringstream oss;
                oss << "port amount evaluated to " << amt << " (must be >= 0)";
                failRuntimeError(oss.str(), makeAmountSrc());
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
        env.port.attrs_ptr = nullptr;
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
        auto makeEpPrefix = [&]() -> std::string {
            return "profiles/" + profile->id + "/extra_ports/" + ep.id;
        };
        auto makeEpEnabledSrc = [&]() -> std::string {
            return makeEpPrefix() + "/enabled";
        };

        bool epEnabled = true;
        if (!evalBoolOrExpr(ep.enabled, true, makeEpEnabledSrc, epEnabled)) {
            return nodeEval;
        }
        if (!epEnabled) {
            evalPort.active = false;
            evalPort.amount_per_craft = 0.0;
            continue;
        }

        std::string_view resolvedResView;
        std::string dynamicRes;
        bool isDynamicRes = false;
        if (ep.resource.has_value()) {
            resolvedResView = *ep.resource;
        } else if (ep.resource_param.has_value()) {
            isDynamicRes = true;
            auto pit = env.params.find(*ep.resource_param);
            if (pit != env.params.end() && pit->second.isResource() &&
                pit->second.asResource().id.has_value()) {
                dynamicRes = *pit->second.asResource().id;
                resolvedResView = dynamicRes;
            }
        } else if (ep.resource_expr.has_value()) {
            isDynamicRes = true;
            auto makeResExprSrc = [&]() -> std::string {
                return makeEpPrefix() + "/resource_expr";
            };
            expr::EvalValue rval;
            if (!evalCompiledExpr(ep.compiled_resource_expr, makeResExprSrc, rval)) {
                return nodeEval;
            }
            if (rval.isString()) {
                dynamicRes = rval.asString();
                resolvedResView = dynamicRes;
            } else if (rval.isResource() && rval.asResource().id.has_value()) {
                dynamicRes = *rval.asResource().id;
                resolvedResView = dynamicRes;
            }
        }

        if (resolvedResView.empty()) {
            evalPort.resource.clear();
            evalPort.active = false;
            evalPort.amount_per_craft = 0.0;
            continue;
        }

        if (pkg.findResource(resolvedResView) == nullptr) {
            return failRuntimeError(
                "resolved resource '" + std::string(resolvedResView) + "' missing from loaded data",
                makeEpPrefix());
        }

        if (isDynamicRes) {
            evalPort.resource.assign(resolvedResView.data(), resolvedResView.size());
        }

        auto makeEpAmountSrc = [&]() -> std::string {
            return makeEpPrefix() + "/amount";
        };
        expr::EvalValue amtVal;
        if (!evalCompiledExpr(ep.compiled_amount, makeEpAmountSrc, amtVal)) {
            return nodeEval;
        }
        double amt = amtVal.asNumber();
        if (!std::isfinite(amt) || amt < -1e-9) {
            std::ostringstream oss;
            oss << "extra_port amount evaluated to " << amt << " (must be >= 0)";
            return failRuntimeError(oss.str(), makeEpAmountSrc());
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
    const size_t estMetricCount = profile->metric_order.size() + crp.metric_override_order.size();
    nodeEval.metric_coeffs.reserve(estMetricCount);
    auto evalOneMetric = [&](const std::string& mid, bool isOverridden) -> bool {
        const ProfileMetricEntry& mentry = isOverridden
            ? crp.metric_overrides.at(mid)
            : profile->metrics.at(mid);
        if (linearMetricsOnly &&
            mentry.form != MetricFormKind::PerMachine &&
            mentry.form != MetricFormKind::PerCraft) {
            return true;
        }
        auto makeMetricPrefix = [&]() -> std::string {
            return isOverridden
                ? ("recipes/" + recipe->id + "/overrides/metrics/" + mid)
                : ("profiles/" + profile->id + "/metrics/" + mid);
        };
        auto makeMetricEnabledSrc = [&]() -> std::string {
            return makeMetricPrefix() + "/enabled";
        };

        bool mEnabled = true;
        if (!evalBoolOrExpr(mentry.enabled, true, makeMetricEnabledSrc, mEnabled)) {
            return false;
        }

        if (!mEnabled) {
            nodeEval.metric_coeffs.push_back(EvaluatedMetricCoeff{mid, false, mentry.form, 0.0});
            return true;
        }

        double coeff = 0.0;
        if (mentry.form == MetricFormKind::PerMachine || mentry.form == MetricFormKind::PerCraft) {
            expr::EvalValue cval;
            if (!evalCompiledExpr(mentry.compiled_expr, makeMetricPrefix, cval)) {
                return false;
            }
            coeff = expr::normalizeZero(cval.asNumber());
        }

        nodeEval.metric_coeffs.push_back(EvaluatedMetricCoeff{mid, true, mentry.form, coeff});
        return true;
    };

    if (linearMetricsOnly && crp.metric_overrides.empty() &&
        !profile->ordered_metrics.empty()) {
        for (const ProfileMetricEntry* mp : profile->ordered_linear_metrics) {
            const ProfileMetricEntry& mentry = *mp;
            const std::string& mid = mentry.metric_id;
            auto makeMetricPrefix = [&]() -> std::string {
                return "profiles/" + profile->id + "/metrics/" + mid;
            };
            auto makeMetricEnabledSrc = [&]() -> std::string {
                return makeMetricPrefix() + "/enabled";
            };
            bool mEnabled = true;
            if (!evalBoolOrExpr(mentry.enabled, true, makeMetricEnabledSrc, mEnabled)) {
                return nodeEval;
            }
            if (!mEnabled) {
                nodeEval.metric_coeffs.push_back(EvaluatedMetricCoeff{mid, false, mentry.form, 0.0});
                continue;
            }
            double coeff = 0.0;
            expr::EvalValue cval;
            if (!evalCompiledExpr(mentry.compiled_expr, makeMetricPrefix, cval)) {
                return nodeEval;
            }
            coeff = expr::normalizeZero(cval.asNumber());
            nodeEval.metric_coeffs.push_back(EvaluatedMetricCoeff{mid, true, mentry.form, coeff});
        }
        return nodeEval;
    }

    for (const std::string& mid : profile->metric_order) {
        const bool isOverridden = (crp.metric_overrides.find(mid) != crp.metric_overrides.end());
        if (!evalOneMetric(mid, isOverridden)) {
            return nodeEval;
        }
    }
    for (const std::string& mid : crp.metric_override_order) {
        if (profile->metrics.find(mid) != profile->metrics.end()) {
            continue;
        }
        if (!evalOneMetric(mid, true)) {
            return nodeEval;
        }
    }

    return nodeEval;
}

void evaluateNodeFast(
    const GamePackage& pkg,
    const Machine& machine,
    const Recipe& recipe,
    const Profile& profile,
    std::span<const std::pair<uint32_t, expr::FastVal>> paramOverrides,
    const ResolvedGlobals& globals,
    NodeEvalScratch& scratch) {
    const expr::PackEvalIndex* packIdx = pkg.base_eval_env.pack_index;
    const size_t paramCount = profile.params.size();
    const bool hasPreIdxProfile =
        (packIdx != nullptr) &&
        (profile.resolved_param_indices.size() == paramCount) &&
        (profile.param_is_port_bound.size() == paramCount) &&
        (profile.ordered_compiled_lets.size() == profile.let_evaluation_order.size()) &&
        (profile.extra_port_res_idx.size() == profile.extra_ports.size()) &&
        (profile.extra_port_param_idx.size() == profile.extra_ports.size()) &&
        (globals.fast_values.size() == pkg.globals.size());

    bool needFallback = !hasPreIdxProfile;
    if (!needFallback && !recipe.compiled_by_profile.empty()) {
        auto crpIt = recipe.compiled_by_profile.find(profile.id);
        if (crpIt != recipe.compiled_by_profile.end()) {
            const auto& crp = crpIt->second;
            if (crp.has_let_overrides || !crp.extra_requires.empty() ||
                crp.craft_time_override.has_value() ||
                crp.input_amount_override.has_value() ||
                crp.output_amount_override.has_value() ||
                crp.port_enabled_override.is_present ||
                crp.input_enabled_override.is_present ||
                crp.output_enabled_override.is_present ||
                !crp.metric_overrides.empty()) {
                needFallback = true;
            } else {
                for (const auto& cp : crp.in_ports) {
                    if (cp.has_resource_expr || cp.compiled_enabled.is_present || cp.has_amount_expr) {
                        needFallback = true;
                        break;
                    }
                }
                if (!needFallback) {
                    for (const auto& cp : crp.out_ports) {
                        if (cp.has_resource_expr || cp.compiled_enabled.is_present || cp.has_amount_expr) {
                            needFallback = true;
                            break;
                        }
                    }
                }
            }
        }
    }
    if (!needFallback) {
        for (size_t pi = 0; pi < paramCount; ++pi) {
            const uint32_t gpi = profile.resolved_param_indices[pi];
            if (gpi >= pkg.parameters.size() || pkg.parameters[gpi].type == ParameterType::Slots) {
                needFallback = true;
                break;
            }
        }
    }
    if (!needFallback && !profile.ordered_metrics.empty()) {
        for (const ProfileMetricEntry* mp : profile.ordered_linear_metrics) {
            if (mp->metric_idx == UINT32_MAX) {
                needFallback = true;
                break;
            }
        }
    }

    auto runFallback = [&]() {
        scratch.used_fallback = true;
        scratch.fallback_params_tmp.clear();
        for (const auto& [pIdx, fv] : paramOverrides) {
            if (pIdx >= pkg.parameters.size()) continue;
            const auto& pdef = pkg.parameters[pIdx];
            switch (fv.kind) {
                case expr::FastValKind::Number:
                    scratch.fallback_params_tmp[pdef.id] = ParamValue::number(fv.d);
                    break;
                case expr::FastValKind::Bool:
                    scratch.fallback_params_tmp[pdef.id] = ParamValue::boolean(fv.b);
                    break;
                case expr::FastValKind::IndexedOption:
                    if (packIdx != nullptr && fv.opt.set_idx >= 0 && fv.opt.opt_idx >= 0) {
                        scratch.fallback_params_tmp[pdef.id] = ParamValue::string(
                            packIdx->option_sets[static_cast<size_t>(fv.opt.set_idx)]
                                .option_keys[static_cast<size_t>(fv.opt.opt_idx)]);
                    } else {
                        scratch.fallback_params_tmp[pdef.id] = ParamValue::null();
                    }
                    break;
                case expr::FastValKind::IndexedResource:
                    if (packIdx != nullptr && fv.res_idx >= 0) {
                        scratch.fallback_params_tmp[pdef.id] = ParamValue::string(
                            packIdx->resource_ids[static_cast<size_t>(fv.res_idx)]);
                    } else {
                        scratch.fallback_params_tmp[pdef.id] = ParamValue::null();
                    }
                    break;
                case expr::FastValKind::StringPtr:
                    scratch.fallback_params_tmp[pdef.id] =
                        fv.str_ptr ? ParamValue::string(*fv.str_ptr) : ParamValue::null();
                    break;
                default:
                    scratch.fallback_params_tmp[pdef.id] = ParamValue::null();
                    break;
            }
        }
        scratch.fallback_eval = evaluateNode(
            pkg, machine, recipe, profile, scratch.fallback_params_tmp, globals, {},
            /*collectUi=*/false, /*linearMetricsOnly=*/true, /*collectPostSolveCache=*/false);
        scratch.status = scratch.fallback_eval.status;
        scratch.craft_time_s = scratch.fallback_eval.craft_time_s;
        scratch.first_error_msg.clear();
        if (!scratch.fallback_eval.messages.empty()) {
            scratch.first_error_msg = scratch.fallback_eval.messages.front().text;
        }
    };

    if (needFallback) {
        runFallback();
        return;
    }

    // Reset reusable scratch state (zero heap allocations after first call)
    scratch.used_fallback = false;
    scratch.has_boxed_param = false;
    scratch.status = EvalStatus::OK;
    scratch.first_error_msg.clear();
    scratch.craft_time_s = 0.0;
    scratch.active_ports.clear();
    scratch.linear_metrics.clear();
    if (!globals.all_ok) {
        scratch.warned_globals.clear();
    }

    const size_t totalParams = pkg.parameters.size();
    if (scratch.param_fast.size() < totalParams) {
        scratch.param_fast.resize(totalParams);
        scratch.param_fast_gen.assign(totalParams, 0);
        scratch.failed_param_gen.assign(totalParams, 0);
    }
    if (++scratch.param_gen == 0) {
        std::fill(scratch.param_fast_gen.begin(), scratch.param_fast_gen.end(), 0);
        scratch.param_gen = 1;
    }
    if (++scratch.failed_gen == 0) {
        std::fill(scratch.failed_param_gen.begin(), scratch.failed_param_gen.end(), 0);
        scratch.failed_gen = 1;
    }
    const uint32_t curParamGen = scratch.param_gen;
    const uint32_t curFailedGen = scratch.failed_gen;

    const size_t letCount = profile.let_evaluation_order.size();
    if (scratch.let_fast.size() < letCount) {
        scratch.let_fast.resize(letCount);
    }
    if (scratch.param_visible.size() < paramCount) {
        scratch.param_visible.resize(paramCount);
    }

    expr::EvalEnv& env = scratch.env;
    if (scratch.bound_base != &pkg.base_eval_env) {
        env = expr::EvalEnv::withBase(pkg.base_eval_env);
        scratch.bound_base = &pkg.base_eval_env;
    }
    env.globals_ptr = &globals.eval_values;
    env.globals_fast = globals.fast_values.data();
    env.globals_fast_count = globals.fast_values.size();
    env.params_fast = scratch.param_fast.data();
    env.params_fast_gen = scratch.param_fast_gen.data();
    env.params_fast_cur_gen = curParamGen;
    env.params_fast_count = totalParams;
    env.lets_fast = scratch.let_fast.data();
    env.lets_fast_count = letCount;
    env.has_fast_option_value = false;

    env.machine_id_ptr = &machine.id;
    env.machine.speed = machine.speed;
    env.machine_fast_attrs = machine.fast_attrs.data();
    env.machine_fast_attrs_count = machine.fast_attrs.size();

    env.recipe_id_ptr = &recipe.id;
    env.recipe.time = recipe.time_seconds;
    env.recipe.time_raw = recipe.time_raw;
    env.recipe.input_items_total = recipe.input_items_total;
    env.recipe.input_fluids_total = recipe.input_fluids_total;
    env.recipe.output_items_total = recipe.output_items_total;
    env.recipe.output_fluids_total = recipe.output_fluids_total;
    env.recipe_fast_attrs = recipe.fast_attrs.data();
    env.recipe_fast_attrs_count = recipe.fast_attrs.size();

    env.port_dir_ptr = nullptr;
    env.port_base_res_idx = -2;
    env.port_res_idx = -2;
    env.port_fast_attrs = nullptr;
    env.port_fast_attrs_count = 0;

    auto setFirstError = [&](EvalStatus sev, std::string_view errMsg, std::string_view src) {
        upgradeStatus(scratch.status, sev);
        if (scratch.first_error_msg.empty() && (sev == EvalStatus::ERROR || sev == EvalStatus::BLOCKED)) {
            if (sev == EvalStatus::ERROR) {
                scratch.first_error_msg = expr::formatRuntimeError(machine.name, errMsg, src, recipe.id);
            } else {
                scratch.first_error_msg.assign(errMsg.data(), errMsg.size());
            }
        }
    };

    auto checkGlobals = [&](const expr::CompiledExpr& cexpr) -> bool {
        if (globals.all_ok || cexpr.referenced_globals.empty()) {
            return true;
        }
        for (const std::string& gid : cexpr.referenced_globals) {
            auto stIt = globals.status_by_global.find(gid);
            if (stIt == globals.status_by_global.end()) continue;
            const EvalStatus gst = stIt->second;
            if (gst == EvalStatus::ERROR || gst == EvalStatus::BLOCKED) {
                upgradeStatus(scratch.status, gst);
                if (scratch.first_error_msg.empty()) {
                    auto msgIt = globals.messages_by_global.find(gid);
                    if (msgIt != globals.messages_by_global.end() && !msgIt->second.empty()) {
                        scratch.first_error_msg = msgIt->second.front().text;
                    }
                }
                return false;
            }
            if (gst == EvalStatus::WARNING && scratch.warned_globals.insert(gid).second) {
                upgradeStatus(scratch.status, EvalStatus::WARNING);
            }
        }
        return true;
    };

    auto hasFailedParamFast = [&](const expr::CompiledExpr& cexpr) -> bool {
        for (const std::string& pid : cexpr.referenced_params) {
            auto pit = packIdx->param_index.find(pid);
            if (pit != packIdx->param_index.end() &&
                scratch.failed_param_gen[static_cast<size_t>(pit->second)] == curFailedGen) {
                return true;
            }
        }
        return false;
    };

    auto evalExprFastChecked = [&](const expr::CompiledExpr& cexpr,
                                   auto&& makeSrc,
                                   expr::FastVal& outVal) -> bool {
        if (!checkGlobals(cexpr)) {
            return false;
        }
        if (!expr::evaluateFast(cexpr, env, outVal, scratch.eval_boxed_tmp, scratch.eval_err_tmp)) {
            setFirstError(EvalStatus::ERROR, scratch.eval_err_tmp, makeSrc());
            return false;
        }
        return true;
    };

    auto evalBoolOrExprFast = [&](const BoolOrExpr& be,
                                  bool defaultVal,
                                  auto&& makeSrc,
                                  bool& outBool) -> bool {
        if (!be.is_present) {
            outBool = defaultVal;
            return true;
        }
        if (be.is_literal) {
            outBool = be.literal_value;
            return true;
        }
        expr::FastVal fv;
        if (!evalExprFastChecked(be.compiled_expr, makeSrc, fv)) {
            return false;
        }
        outBool = (fv.kind == expr::FastValKind::Bool) ? fv.b : false;
        return true;
    };

    auto bindPortFast = [&](const RecipePort& p) {
        env.port_dir_ptr = &p.dir;
        env.port.amount = p.amount;
        env.port.chance = p.chance;
        env.port.catalyst = p.catalyst;
        env.port.index = static_cast<double>(p.index);
        env.port_base_res_idx = p.resolved_res_idx;
        env.port_res_idx = -1;
        env.port_fast_attrs = p.fast_attrs.data();
        env.port_fast_attrs_count = p.fast_attrs.size();
    };

    auto clearPortFast = [&]() {
        env.port_dir_ptr = nullptr;
        env.port_base_res_idx = -2;
        env.port_res_idx = -2;
        env.port_fast_attrs = nullptr;
        env.port_fast_attrs_count = 0;
    };

    auto findOverride = [&](uint32_t gpi) -> const expr::FastVal* {
        for (const auto& [ok, ov] : paramOverrides) {
            if (ok == gpi) return &ov;
        }
        return nullptr;
    };

    // Check recipe compatibility against profile
    if (std::find(recipe.compatible_profile_ids.begin(),
                  recipe.compatible_profile_ids.end(),
                  profile.id) == recipe.compatible_profile_ids.end()) {
        setFirstError(
            EvalStatus::ERROR,
            "Machine '" + machine.id + "' (profile '" + profile.id +
                "') cannot run recipe '" + recipe.id + "'",
            "recipe");
        return;
    }

    // Step 1: Resolve profile parameters in exact order (zero heap allocs)
    bool step1Failed = false;
    for (size_t pi = 0; pi < paramCount; ++pi) {
        const uint32_t gpi = profile.resolved_param_indices[pi];
        const ParameterDef& pdef = pkg.parameters[gpi];

        // Fast O(1) skip for hidden port-bound resource_choice params when recipe has none
        bool boundPort = false;
        if (profile.param_is_port_bound[pi]) {
            if (!recipe.has_any_resource_param) {
                scratch.param_visible[pi] = 0;
                scratch.param_fast[gpi] = pdef.hidden_default_fast;
                scratch.param_fast_gen[gpi] = curParamGen;
                continue;
            }
            const RecipePort* rport = findUniquePortForResourceParam(recipe, pdef.id);
            if (rport == nullptr) {
                scratch.param_visible[pi] = 0;
                scratch.param_fast[gpi] = pdef.hidden_default_fast;
                scratch.param_fast_gen[gpi] = curParamGen;
                continue;
            }
            bindPortFast(*rport);
            boundPort = true;
        }

        // Evaluate visible_if
        bool visible = true;
        if (pdef.visible_if.is_present) {
            if (pdef.visible_if.is_literal) {
                visible = pdef.visible_if.literal_value;
            } else {
                if (!checkGlobals(pdef.visible_if.compiled_expr)) {
                    if (boundPort) clearPortFast();
                    scratch.param_visible[pi] = 1;
                    scratch.failed_param_gen[gpi] = curFailedGen;
                    step1Failed = true;
                    continue;
                }
                if (step1Failed && hasFailedParamFast(pdef.visible_if.compiled_expr)) {
                    if (boundPort) clearPortFast();
                    scratch.param_visible[pi] = 0;
                    scratch.failed_param_gen[gpi] = curFailedGen;
                    continue;
                }
                expr::FastVal fv;
                if (!expr::evaluateFast(
                        pdef.visible_if.compiled_expr, env, fv,
                        scratch.eval_boxed_tmp, scratch.eval_err_tmp)) {
                    if (boundPort) clearPortFast();
                    setFirstError(EvalStatus::ERROR, scratch.eval_err_tmp,
                                  "parameters/" + pdef.id + "/visible_if");
                    scratch.param_visible[pi] = 1;
                    scratch.failed_param_gen[gpi] = curFailedGen;
                    step1Failed = true;
                    continue;
                }
                visible = (fv.kind == expr::FastValKind::Bool) && fv.b;
            }
        }

        scratch.param_visible[pi] = visible ? 1 : 0;
        if (!visible) {
            if (boundPort) clearPortFast();
            scratch.param_fast[gpi] = pdef.hidden_default_fast;
            scratch.param_fast_gen[gpi] = curParamGen;
            continue;
        }

        const expr::FastVal* ovPtr = paramOverrides.empty() ? nullptr : findOverride(gpi);
        bool paramOk = true;
        bool deferred = false;
        expr::FastVal resolvedFv;

        switch (pdef.type) {
            case ParameterType::Number:
            case ParameterType::Int: {
                bool hasMin = pdef.min.is_present;
                bool hasMax = pdef.max.is_present;
                double minVal = 0.0;
                double maxVal = 0.0;
                auto evalBound = [&](const ScalarOrExpr& b, const char* fld,
                                     const char* nfMsg, bool& hasB, double& outV) -> bool {
                    if (!hasB) return true;
                    if (b.is_literal) {
                        outV = b.literal_value;
                        return true;
                    }
                    if (!checkGlobals(b.compiled_expr)) return false;
                    if (step1Failed && hasFailedParamFast(b.compiled_expr)) {
                        hasB = false;
                        deferred = true;
                        return true;
                    }
                    expr::FastVal fv;
                    if (!expr::evaluateFast(
                            b.compiled_expr, env, fv,
                            scratch.eval_boxed_tmp, scratch.eval_err_tmp)) {
                        setFirstError(EvalStatus::ERROR, scratch.eval_err_tmp,
                                      "parameters/" + pdef.id + "/" + fld);
                        return false;
                    }
                    if (!std::isfinite(fv.d)) {
                        setFirstError(EvalStatus::ERROR, nfMsg,
                                      "parameters/" + pdef.id + "/" + fld);
                        return false;
                    }
                    outV = fv.d;
                    return true;
                };
                if (!evalBound(pdef.min, "min", "non-finite min bound", hasMin, minVal) ||
                    !evalBound(pdef.max, "max", "non-finite max bound", hasMax, maxVal)) {
                    paramOk = false;
                    break;
                }
                if (pdef.type == ParameterType::Int) {
                    if (hasMin) minVal = std::ceil(minVal - 1e-9);
                    if (hasMax) maxVal = std::floor(maxVal + 1e-9);
                }
                if (hasMin && hasMax && minVal > maxVal) {
                    setFirstError(EvalStatus::ERROR, "min > max",
                                  "parameters/" + pdef.id + "/min");
                    paramOk = false;
                    break;
                }
                if (deferred) {
                    paramOk = false;
                    break;
                }
                double defVal = (pdef.has_default && pdef.default_value.isNumber())
                    ? pdef.default_value.asNumber()
                    : 0.0;
                if (pdef.type == ParameterType::Int) defVal = std::round(defVal);
                double val = defVal;
                if (ovPtr != nullptr) {
                    if (ovPtr->kind != expr::FastValKind::Number || !std::isfinite(ovPtr->d)) {
                        upgradeStatus(scratch.status, EvalStatus::WARNING);
                        val = defVal;
                    } else {
                        val = ovPtr->d;
                        if (pdef.type == ParameterType::Int) {
                            const double rounded = std::round(val);
                            if (std::abs(val - rounded) > 1e-9) {
                                upgradeStatus(scratch.status, EvalStatus::WARNING);
                            }
                            val = rounded;
                        }
                        if ((hasMin && val < minVal) || (hasMax && val > maxVal)) {
                            if (hasMin && val < minVal) val = minVal;
                            if (hasMax && val > maxVal) val = maxVal;
                            upgradeStatus(scratch.status, EvalStatus::WARNING);
                        }
                    }
                }
                if (hasMin && val < minVal) val = minVal;
                if (hasMax && val > maxVal) val = maxVal;
                resolvedFv = expr::FastVal::number(val);
                break;
            }
            case ParameterType::Bool: {
                bool val = (pdef.has_default && pdef.default_value.isBool())
                    ? pdef.default_value.asBool()
                    : false;
                if (ovPtr != nullptr) {
                    if (ovPtr->kind == expr::FastValKind::Bool) {
                        val = ovPtr->b;
                    } else {
                        upgradeStatus(scratch.status, EvalStatus::WARNING);
                    }
                }
                resolvedFv = expr::FastVal::boolean(val);
                break;
            }
            case ParameterType::Enum: {
                if (pdef.allowed_if.is_present && !pdef.allowed_if.is_literal &&
                    step1Failed && hasFailedParamFast(pdef.allowed_if.compiled_expr)) {
                    paramOk = false;
                    deferred = true;
                    break;
                }
                const int32_t setIdx = pdef.option_set_idx;
                const size_t optCount = (setIdx >= 0)
                    ? packIdx->option_sets[static_cast<size_t>(setIdx)].option_keys.size()
                    : 0;
                bool fatalSubExpr = false;
                bool allowedGlobalsChecked = false;
                auto isOptAllowed = [&](int32_t optIdx) -> bool {
                    if (setIdx < 0 || optIdx < 0 || static_cast<size_t>(optIdx) >= optCount) {
                        return false;
                    }
                    if (!pdef.allowed_if.is_present) return true;
                    if (pdef.allowed_if.is_literal) return pdef.allowed_if.literal_value;
                    if (!allowedGlobalsChecked) {
                        allowedGlobalsChecked = true;
                        if (!checkGlobals(pdef.allowed_if.compiled_expr)) {
                            fatalSubExpr = true;
                            return false;
                        }
                    }
                    env.has_fast_option_value = true;
                    env.fast_option_value = expr::FastVal::indexedOption(setIdx, optIdx);
                    expr::FastVal fv;
                    const bool ok = expr::evaluateFast(
                        pdef.allowed_if.compiled_expr, env, fv,
                        scratch.eval_boxed_tmp, scratch.eval_err_tmp);
                    env.has_fast_option_value = false;
                    if (!ok) {
                        setFirstError(EvalStatus::ERROR, scratch.eval_err_tmp,
                                      "parameters/" + pdef.id + "/allowed_if");
                        fatalSubExpr = true;
                        return false;
                    }
                    return (fv.kind == expr::FastValKind::Bool) && fv.b;
                };

                bool resolved = false;
                int32_t chosenOptIdx = -1;
                bool storedFailed = false;
                if (ovPtr != nullptr) {
                    if (ovPtr->kind == expr::FastValKind::Unset) {
                        if (pdef.allow_none) {
                            resolved = true;
                            chosenOptIdx = -1;
                        } else {
                            storedFailed = true;
                        }
                    } else if (ovPtr->kind == expr::FastValKind::IndexedOption &&
                               ovPtr->opt.set_idx == setIdx) {
                        if (ovPtr->opt.opt_idx < 0) {
                            if (pdef.allow_none) {
                                resolved = true;
                                chosenOptIdx = -1;
                            } else {
                                storedFailed = true;
                            }
                        } else if (isOptAllowed(ovPtr->opt.opt_idx)) {
                            resolved = true;
                            chosenOptIdx = ovPtr->opt.opt_idx;
                        } else if (fatalSubExpr) {
                            paramOk = false;
                            break;
                        } else {
                            storedFailed = true;
                        }
                    } else {
                        storedFailed = true;
                    }
                }
                if (!resolved && pdef.has_default) {
                    if (pdef.default_value.isNull() && pdef.allow_none) {
                        resolved = true;
                        chosenOptIdx = -1;
                    } else if (pdef.default_option_idx >= 0) {
                        if (isOptAllowed(pdef.default_option_idx)) {
                            resolved = true;
                            chosenOptIdx = pdef.default_option_idx;
                        } else if (fatalSubExpr) {
                            paramOk = false;
                            break;
                        }
                    }
                }
                if (!resolved && setIdx >= 0) {
                    for (size_t oi = 0; oi < optCount; ++oi) {
                        if (isOptAllowed(static_cast<int32_t>(oi))) {
                            resolved = true;
                            chosenOptIdx = static_cast<int32_t>(oi);
                            break;
                        }
                        if (fatalSubExpr) {
                            paramOk = false;
                            break;
                        }
                    }
                }
                if (!paramOk) break;
                if (!resolved) {
                    if (pdef.allow_none) {
                        chosenOptIdx = -1;
                    } else {
                        setFirstError(
                            EvalStatus::BLOCKED,
                            "No allowed value for parameter '" +
                                (pdef.label.empty() ? pdef.id : pdef.label) + "'",
                            "parameters/" + pdef.id);
                        paramOk = false;
                        break;
                    }
                }
                if (storedFailed) {
                    upgradeStatus(scratch.status, EvalStatus::WARNING);
                }
                resolvedFv = expr::FastVal::indexedOption(setIdx, chosenOptIdx);
                break;
            }
            case ParameterType::ResourceChoice: {
                if (pdef.allowed_if.is_present && !pdef.allowed_if.is_literal &&
                    step1Failed && hasFailedParamFast(pdef.allowed_if.compiled_expr)) {
                    paramOk = false;
                    deferred = true;
                    break;
                }
                bool fatalSubExpr = false;
                bool allowedGlobalsChecked = false;
                auto isResAllowed = [&](int32_t resIdx) -> bool {
                    if (resIdx < 0) return false;
                    if (!pdef.allowed_if.is_present) return true;
                    if (pdef.allowed_if.is_literal) return pdef.allowed_if.literal_value;
                    if (!allowedGlobalsChecked) {
                        allowedGlobalsChecked = true;
                        if (!checkGlobals(pdef.allowed_if.compiled_expr)) {
                            fatalSubExpr = true;
                            return false;
                        }
                    }
                    env.has_fast_option_value = true;
                    env.fast_option_value = expr::FastVal::indexedResource(resIdx);
                    expr::FastVal fv;
                    const bool ok = expr::evaluateFast(
                        pdef.allowed_if.compiled_expr, env, fv,
                        scratch.eval_boxed_tmp, scratch.eval_err_tmp);
                    env.has_fast_option_value = false;
                    if (!ok) {
                        setFirstError(EvalStatus::ERROR, scratch.eval_err_tmp,
                                      "parameters/" + pdef.id + "/allowed_if");
                        fatalSubExpr = true;
                        return false;
                    }
                    return (fv.kind == expr::FastValKind::Bool) && fv.b;
                };
                auto isCandidateRes = [&](int32_t resIdx) -> bool {
                    for (int32_t ci : pdef.candidate_res_indices) {
                        if (ci == resIdx) return true;
                    }
                    return false;
                };
                bool resolved = false;
                int32_t chosenResIdx = -1;
                bool storedFailed = false;
                if (ovPtr != nullptr) {
                    if (ovPtr->kind == expr::FastValKind::Unset) {
                        if (pdef.allow_none) {
                            resolved = true;
                        } else {
                            storedFailed = true;
                        }
                    } else if (ovPtr->kind == expr::FastValKind::IndexedResource) {
                        if (ovPtr->res_idx < 0) {
                            if (pdef.allow_none) {
                                resolved = true;
                            } else {
                                storedFailed = true;
                            }
                        } else if (isCandidateRes(ovPtr->res_idx) && isResAllowed(ovPtr->res_idx)) {
                            resolved = true;
                            chosenResIdx = ovPtr->res_idx;
                        } else if (fatalSubExpr) {
                            paramOk = false;
                            break;
                        } else {
                            storedFailed = true;
                        }
                    } else {
                        storedFailed = true;
                    }
                }
                if (!resolved && pdef.has_default) {
                    if (pdef.default_value.isNull() && pdef.allow_none) {
                        resolved = true;
                    } else if (pdef.default_resource_idx >= 0 &&
                               isCandidateRes(pdef.default_resource_idx)) {
                        if (isResAllowed(pdef.default_resource_idx)) {
                            resolved = true;
                            chosenResIdx = pdef.default_resource_idx;
                        } else if (fatalSubExpr) {
                            paramOk = false;
                            break;
                        }
                    }
                }
                if (!resolved) {
                    for (int32_t candResIdx : pdef.candidate_res_indices) {
                        if (isResAllowed(candResIdx)) {
                            resolved = true;
                            chosenResIdx = candResIdx;
                            break;
                        }
                        if (fatalSubExpr) {
                            paramOk = false;
                            break;
                        }
                    }
                }
                if (!paramOk) break;
                if (!resolved) {
                    if (pdef.allow_none) {
                        chosenResIdx = -1;
                    } else {
                        setFirstError(
                            EvalStatus::BLOCKED,
                            "No allowed value for parameter '" +
                                (pdef.label.empty() ? pdef.id : pdef.label) + "'",
                            "parameters/" + pdef.id);
                        paramOk = false;
                        break;
                    }
                }
                if (storedFailed) {
                    upgradeStatus(scratch.status, EvalStatus::WARNING);
                }
                resolvedFv = expr::FastVal::indexedResource(chosenResIdx);
                break;
            }
            case ParameterType::Slots:
                runFallback();
                return;
        }

        if (boundPort) clearPortFast();
        if (!paramOk) {
            scratch.failed_param_gen[gpi] = curFailedGen;
            step1Failed = true;
            continue;
        }
        scratch.param_fast[gpi] = resolvedFv;
        scratch.param_fast_gen[gpi] = curParamGen;
    }

    if (step1Failed) {
        return;
    }

    // Step 2: Evaluate lets in topological order into flat array
    for (size_t li = 0; li < letCount; ++li) {
        const expr::CompiledExpr* lexpr = profile.ordered_compiled_lets[li];
        if (lexpr == nullptr) continue;
        if (!evalExprFastChecked(
                *lexpr,
                [&]() {
                    return "profiles/" + profile.id + "/let/" + profile.let_evaluation_order[li];
                },
                scratch.let_fast[li])) {
            return;
        }
    }

    // Step 3: Evaluate requires rules in order
    for (size_t i = 0; i < profile.requires_rules.size(); ++i) {
        const RequireRule& rrule = profile.requires_rules[i];
        expr::FastVal rval;
        if (!evalExprFastChecked(
                rrule.compiled_expr,
                [&]() { return "profiles/" + profile.id + "/requires/" + std::to_string(i); },
                rval)) {
            return;
        }
        if (rval.kind != expr::FastValKind::Bool || !rval.b) {
            setFirstError(EvalStatus::BLOCKED, rrule.message,
                          "profiles/" + profile.id + "/requires/" + std::to_string(i));
            return;
        }
    }

    // Step 4: Evaluate craft_time
    {
        expr::FastVal ctVal;
        if (!evalExprFastChecked(
                profile.compiled_craft_time,
                [&]() { return "profiles/" + profile.id + "/craft_time"; },
                ctVal)) {
            return;
        }
        const double ct = ctVal.d;
        if (!std::isfinite(ct) || ct <= 0.0) {
            setFirstError(EvalStatus::ERROR, "craft_time must be > 0",
                          "profiles/" + profile.id + "/craft_time");
            return;
        }
        scratch.craft_time_s = expr::normalizeZero(ct);
        env.craft_time = scratch.craft_time_s;
    }

    // Step 5: Evaluate recipe ports (static in/out)
    auto evalPortGroupFast = [&](const std::vector<RecipePort>& rports, bool isIn) -> bool {
        const BoolOrExpr* effEnabled = nullptr;
        if (isIn && profile.input_enabled.is_present) {
            effEnabled = &profile.input_enabled;
        } else if (!isIn && profile.output_enabled.is_present) {
            effEnabled = &profile.output_enabled;
        } else if (profile.port_enabled.is_present) {
            effEnabled = &profile.port_enabled;
        }
        const bool enabledRefsPortRes =
            (effEnabled != nullptr && !effEnabled->is_literal &&
             effEnabled->compiled_expr.references_port_resource);
        const expr::CompiledExpr& effAmount = isIn
            ? profile.compiled_input_amount
            : profile.compiled_output_amount;

        for (size_t i = 0; i < rports.size(); ++i) {
            const RecipePort& p = rports[i];
            bindPortFast(p);

            bool portEnabled = true;
            if (!enabledRefsPortRes && effEnabled != nullptr) {
                if (!evalBoolOrExprFast(
                        *effEnabled, true,
                        [&]() { return "profiles/" + profile.id + (isIn ? "/input_enabled" : "/output_enabled"); },
                        portEnabled)) {
                    clearPortFast();
                    return false;
                }
                if (!portEnabled) continue;
            }

            int32_t resIdx = p.resolved_res_idx;
            if (p.resource_param_idx >= 0 &&
                static_cast<size_t>(p.resource_param_idx) < totalParams &&
                scratch.param_fast_gen[static_cast<size_t>(p.resource_param_idx)] == curParamGen) {
                const auto& pf = scratch.param_fast[static_cast<size_t>(p.resource_param_idx)];
                if (pf.kind == expr::FastValKind::IndexedResource && pf.res_idx >= 0) {
                    resIdx = pf.res_idx;
                }
            }
            if (resIdx < 0) continue;
            env.port_res_idx = resIdx;

            if (enabledRefsPortRes && effEnabled != nullptr) {
                if (!evalBoolOrExprFast(
                        *effEnabled, true,
                        [&]() { return "profiles/" + profile.id + (isIn ? "/input_enabled" : "/output_enabled"); },
                        portEnabled)) {
                    clearPortFast();
                    return false;
                }
                if (!portEnabled) continue;
            }

            expr::FastVal amtVal;
            if (!evalExprFastChecked(
                    effAmount,
                    [&]() { return "profiles/" + profile.id + (isIn ? "/input_amount" : "/output_amount"); },
                    amtVal)) {
                clearPortFast();
                return false;
            }
            const double amt = amtVal.d;
            if (!std::isfinite(amt) || amt < -1e-9) {
                clearPortFast();
                setFirstError(EvalStatus::ERROR, "port amount must be >= 0",
                              "recipes/" + recipe.id + "/" + p.dir + "/" + std::to_string(i));
                return false;
            }
            if (amt > 1e-9) {
                scratch.active_ports.push_back(FastEvaluatedPort{
                    &p.slot_key,
                    static_cast<uint32_t>(resIdx),
                    isIn,
                    /*is_extra=*/false,
                    expr::normalizeZero(amt)
                });
            }
        }
        clearPortFast();
        return true;
    };

    if (!evalPortGroupFast(recipe.in, true) || !evalPortGroupFast(recipe.out, false)) {
        return;
    }

    // Step 6: Evaluate extra_ports
    for (size_t i = 0; i < profile.extra_ports.size(); ++i) {
        const ExtraPortDef& ep = profile.extra_ports[i];
        bool epEnabled = true;
        if (!evalBoolOrExprFast(
                ep.enabled, true,
                [&]() { return "profiles/" + profile.id + "/extra_ports/" + ep.id + "/enabled"; },
                epEnabled)) {
            return;
        }
        if (!epEnabled) continue;

        int32_t resIdx = profile.extra_port_res_idx[i];
        if (resIdx < 0) {
            if (profile.extra_port_param_idx[i] >= 0) {
                const size_t pi = static_cast<size_t>(profile.extra_port_param_idx[i]);
                if (pi < totalParams && scratch.param_fast_gen[pi] == curParamGen &&
                    scratch.param_fast[pi].kind == expr::FastValKind::IndexedResource) {
                    resIdx = scratch.param_fast[pi].res_idx;
                }
            } else if (ep.resource_expr.has_value()) {
                expr::FastVal rval;
                if (!evalExprFastChecked(
                        ep.compiled_resource_expr,
                        [&]() { return "profiles/" + profile.id + "/extra_ports/" + ep.id + "/resource_expr"; },
                        rval)) {
                    return;
                }
                if (rval.kind == expr::FastValKind::IndexedResource) {
                    resIdx = rval.res_idx;
                } else if (rval.kind == expr::FastValKind::StringPtr && rval.str_ptr != nullptr &&
                           !rval.str_ptr->empty()) {
                    auto rit = packIdx->resource_id_index.find(*rval.str_ptr);
                    if (rit == packIdx->resource_id_index.end()) {
                        setFirstError(
                            EvalStatus::ERROR,
                            "resolved resource '" + *rval.str_ptr + "' missing from loaded data",
                            "profiles/" + profile.id + "/extra_ports/" + ep.id);
                        return;
                    }
                    resIdx = rit->second;
                }
            }
        }
        if (resIdx < 0) continue;

        expr::FastVal amtVal;
        if (!evalExprFastChecked(
                ep.compiled_amount,
                [&]() { return "profiles/" + profile.id + "/extra_ports/" + ep.id + "/amount"; },
                amtVal)) {
            return;
        }
        const double amt = amtVal.d;
        if (!std::isfinite(amt) || amt < -1e-9) {
            setFirstError(EvalStatus::ERROR, "extra_port amount must be >= 0",
                          "profiles/" + profile.id + "/extra_ports/" + ep.id + "/amount");
            return;
        }
        if (amt > 1e-9) {
            scratch.active_ports.push_back(FastEvaluatedPort{
                &ep.slot_key,
                static_cast<uint32_t>(resIdx),
                (ep.dir != "out"),
                /*is_extra=*/true,
                expr::normalizeZero(amt)
            });
        }
    }

    // Step 7: Evaluate ONLY linear metrics (zero hash lookups, zero Value metric visits)
    for (const ProfileMetricEntry* mp : profile.ordered_linear_metrics) {
        const ProfileMetricEntry& mentry = *mp;
        bool mEnabled = true;
        if (!evalBoolOrExprFast(
                mentry.enabled, true,
                [&]() { return "profiles/" + profile.id + "/metrics/" + mentry.metric_id + "/enabled"; },
                mEnabled)) {
            return;
        }
        if (!mEnabled) continue;
        expr::FastVal cval;
        if (!evalExprFastChecked(
                mentry.compiled_expr,
                [&]() { return "profiles/" + profile.id + "/metrics/" + mentry.metric_id; },
                cval)) {
            return;
        }
        scratch.linear_metrics.push_back(FastEvaluatedMetric{
            mentry.metric_idx,
            mentry.form,
            expr::normalizeZero(cval.d)
        });
    }
}

namespace {

bool hasFailedReferencedGlobal(
    const expr::CompiledExpr& cexpr,
    const ResolvedGlobals& globals) {
    for (const std::string& gid : cexpr.referenced_globals) {
        auto it = globals.status_by_global.find(gid);
        if (it != globals.status_by_global.end() &&
            (it->second == EvalStatus::ERROR || it->second == EvalStatus::BLOCKED)) {
            return true;
        }
    }
    return false;
}

bool astReferencesRecipeOrPort(const expr::AstNode* node, bool includeCraftTime) {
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
        case expr::ResolvedAccessKind::PortDir:
        case expr::ResolvedAccessKind::PortAmount:
        case expr::ResolvedAccessKind::PortChance:
        case expr::ResolvedAccessKind::PortCatalyst:
        case expr::ResolvedAccessKind::PortIndex:
        case expr::ResolvedAccessKind::PortBaseResource:
        case expr::ResolvedAccessKind::PortResource:
        case expr::ResolvedAccessKind::PortAttr:
            return true;
        case expr::ResolvedAccessKind::CraftTime:
            if (includeCraftTime) {
                return true;
            }
            break;
        default:
            break;
    }
    if (astReferencesRecipeOrPort(node->left.get(), includeCraftTime) ||
        astReferencesRecipeOrPort(node->right.get(), includeCraftTime)) {
        return true;
    }
    for (const auto& arg : node->args) {
        if (astReferencesRecipeOrPort(arg.get(), includeCraftTime)) {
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

bool astDependsOnDynamicSet(
    const expr::AstNode* node,
    const std::unordered_set<std::string>& recDepParams,
    const std::unordered_set<std::string>& recDepLets,
    bool craftTimeIsRecDep,
    bool optionIsDynamic = true) {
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
        case expr::ResolvedAccessKind::PortDir:
        case expr::ResolvedAccessKind::PortAmount:
        case expr::ResolvedAccessKind::PortChance:
        case expr::ResolvedAccessKind::PortCatalyst:
        case expr::ResolvedAccessKind::PortIndex:
        case expr::ResolvedAccessKind::PortBaseResource:
        case expr::ResolvedAccessKind::PortResource:
        case expr::ResolvedAccessKind::PortAttr:
            return true;
        case expr::ResolvedAccessKind::OptionCandidate:
            if (optionIsDynamic) {
                return true;
            }
            break;
        case expr::ResolvedAccessKind::CraftTime:
            if (craftTimeIsRecDep) {
                return true;
            }
            break;
        case expr::ResolvedAccessKind::ParamAccess:
            if (recDepParams.count(node->resolved_key) > 0) {
                return true;
            }
            break;
        case expr::ResolvedAccessKind::LetVar:
            if (recDepLets.count(node->resolved_key) > 0) {
                return true;
            }
            break;
        default:
            break;
    }
    if (astDependsOnDynamicSet(
            node->left.get(), recDepParams, recDepLets, craftTimeIsRecDep, optionIsDynamic) ||
        astDependsOnDynamicSet(
            node->right.get(), recDepParams, recDepLets, craftTimeIsRecDep, optionIsDynamic)) {
        return true;
    }
    for (const auto& arg : node->args) {
        if (astDependsOnDynamicSet(
                arg.get(), recDepParams, recDepLets, craftTimeIsRecDep, optionIsDynamic)) {
            return true;
        }
    }
    return false;
}

bool compiledDependsOnRecipe(
    const expr::CompiledExpr& cexpr,
    const std::unordered_set<std::string>& recDepParams,
    const std::unordered_set<std::string>& recDepLets,
    bool craftTimeIsRecDep) {
    if (!cexpr.isValid()) {
        return false;
    }
    if (cexpr.references_port || !cexpr.referenced_recipe_attrs.empty()) {
        return true;
    }
    for (const std::string& pid : cexpr.referenced_params) {
        if (recDepParams.count(pid) > 0) {
            return true;
        }
    }
    for (const std::string& lname : cexpr.referenced_lets) {
        if (recDepLets.count(lname) > 0) {
            return true;
        }
    }
    return astReferencesRecipeOrPort(cexpr.root.get(), craftTimeIsRecDep);
}

bool boolOrExprDependsOnRecipe(
    const BoolOrExpr& be,
    const std::unordered_set<std::string>& recDepParams,
    const std::unordered_set<std::string>& recDepLets,
    bool craftTimeIsRecDep) {
    if (!be.is_present || be.is_literal) {
        return false;
    }
    return compiledDependsOnRecipe(be.compiled_expr, recDepParams, recDepLets, craftTimeIsRecDep);
}

bool scalarOrExprDependsOnRecipe(
    const ScalarOrExpr& se,
    const std::unordered_set<std::string>& recDepParams,
    const std::unordered_set<std::string>& recDepLets) {
    if (!se.is_present || se.is_literal) {
        return false;
    }
    return compiledDependsOnRecipe(se.compiled_expr, recDepParams, recDepLets, false);
}

expr::EvalResult evalAstSubtree(const expr::AstNode& sub, const expr::EvalEnv& env) {
    expr::CompiledExpr tmp;
    tmp.root = std::make_unique<expr::AstNode>(sub);
    tmp.type = sub.resolved_type;
    return expr::evaluate(tmp, env);
}

// Conservative machine-level satisfiability check for a boolean AST:
// returns false only when the expression is provably false for all non-overriding recipes
// on `machineEnv` (e.g. `global.power_mode != 'metric' && eu_in > 0` in metric mode).
bool canBoolAstBeTrueForMachine(
    const expr::AstNode* node,
    const std::unordered_set<std::string>& recDepParams,
    const std::unordered_set<std::string>& recDepLets,
    bool craftTimeIsRecDep,
    const expr::EvalEnv& machineEnv,
    bool optionIsDynamic = true) {
    if (node == nullptr) {
        return true;
    }
    if (!astDependsOnDynamicSet(
            node, recDepParams, recDepLets, craftTimeIsRecDep, optionIsDynamic)) {
        const expr::EvalResult res = evalAstSubtree(*node, machineEnv);
        return res.ok && res.value.isBool() && res.value.asBool();
    }
    if (node->kind == expr::AstKind::BinaryOp) {
        if (node->binary_op == expr::BinaryOpKind::And) {
            return canBoolAstBeTrueForMachine(
                       node->left.get(), recDepParams, recDepLets, craftTimeIsRecDep,
                       machineEnv, optionIsDynamic) &&
                   canBoolAstBeTrueForMachine(
                       node->right.get(), recDepParams, recDepLets, craftTimeIsRecDep,
                       machineEnv, optionIsDynamic);
        }
        if (node->binary_op == expr::BinaryOpKind::Or) {
            return canBoolAstBeTrueForMachine(
                       node->left.get(), recDepParams, recDepLets, craftTimeIsRecDep,
                       machineEnv, optionIsDynamic) ||
                   canBoolAstBeTrueForMachine(
                       node->right.get(), recDepParams, recDepLets, craftTimeIsRecDep,
                       machineEnv, optionIsDynamic);
        }
    }
    return true;
}

std::unique_ptr<expr::AstNode> makeScalarLiteralAst(const expr::EvalValue& val) {
    if (val.isNumber()) {
        auto lit = std::make_unique<expr::AstNode>();
        lit->kind = expr::AstKind::NumberLit;
        lit->number_value = val.asNumber();
        lit->resolved_type = expr::ExprType::number();
        return lit;
    }
    if (val.isBool()) {
        auto lit = std::make_unique<expr::AstNode>();
        lit->kind = expr::AstKind::BoolLit;
        lit->bool_value = val.asBool();
        lit->resolved_type = expr::ExprType::boolean();
        return lit;
    }
    if (val.isString()) {
        auto lit = std::make_unique<expr::AstNode>();
        lit->kind = expr::AstKind::StringLit;
        lit->string_value = val.asString();
        lit->resolved_type = expr::ExprType::string();
        return lit;
    }
    return nullptr;
}

// Partially evaluates a compiled AST against `machineEnv` once per machine:
// folds recipe-invariant subtrees to scalar literals, eliminates dead `if(const, a, b)`
// branches, and simplifies short-circuit `&&` / `||` operators.
std::unique_ptr<expr::AstNode> specializeAstForMachine(
    const expr::AstNode* node,
    const std::unordered_set<std::string>& recDepParams,
    const std::unordered_set<std::string>& recDepLets,
    bool craftTimeIsRecDep,
    const expr::EvalEnv& machineEnv,
    bool optionIsDynamic = true) {
    if (node == nullptr) {
        return nullptr;
    }
    if (!astDependsOnDynamicSet(
            node, recDepParams, recDepLets, craftTimeIsRecDep, optionIsDynamic)) {
        const expr::EvalResult res = evalAstSubtree(*node, machineEnv);
        if (res.ok) {
            if (auto lit = makeScalarLiteralAst(res.value)) {
                return lit;
            }
        }
        return std::make_unique<expr::AstNode>(*node);
    }

    if (node->kind == expr::AstKind::Call &&
        node->builtin_func == expr::BuiltinFunc::If &&
        node->args.size() == 3) {
        auto cond = specializeAstForMachine(
            node->args[0].get(), recDepParams, recDepLets, craftTimeIsRecDep,
            machineEnv, optionIsDynamic);
        if (cond && cond->kind == expr::AstKind::BoolLit) {
            return specializeAstForMachine(
                cond->bool_value ? node->args[1].get() : node->args[2].get(),
                recDepParams, recDepLets, craftTimeIsRecDep, machineEnv, optionIsDynamic);
        }
        auto out = std::make_unique<expr::AstNode>();
        out->kind = node->kind;
        out->name = node->name;
        out->resolved_type = node->resolved_type;
        out->access_kind = node->access_kind;
        out->resolved_key = node->resolved_key;
        out->builtin_func = node->builtin_func;
        out->args.reserve(3);
        out->args.push_back(std::move(cond));
        out->args.push_back(specializeAstForMachine(
            node->args[1].get(), recDepParams, recDepLets, craftTimeIsRecDep,
            machineEnv, optionIsDynamic));
        out->args.push_back(specializeAstForMachine(
            node->args[2].get(), recDepParams, recDepLets, craftTimeIsRecDep,
            machineEnv, optionIsDynamic));
        return out;
    }

    if (node->kind == expr::AstKind::BinaryOp &&
        (node->binary_op == expr::BinaryOpKind::And ||
         node->binary_op == expr::BinaryOpKind::Or)) {
        auto lhs = specializeAstForMachine(
            node->left.get(), recDepParams, recDepLets, craftTimeIsRecDep,
            machineEnv, optionIsDynamic);
        if (lhs && lhs->kind == expr::AstKind::BoolLit) {
            if (node->binary_op == expr::BinaryOpKind::And) {
                if (!lhs->bool_value) {
                    return lhs; // false && X -> false
                }
                return specializeAstForMachine(
                    node->right.get(), recDepParams, recDepLets, craftTimeIsRecDep,
                    machineEnv, optionIsDynamic); // true && X -> X
            } else {
                if (lhs->bool_value) {
                    return lhs; // true || X -> true
                }
                return specializeAstForMachine(
                    node->right.get(), recDepParams, recDepLets, craftTimeIsRecDep,
                    machineEnv, optionIsDynamic); // false || X -> X
            }
        }
        auto rhs = specializeAstForMachine(
            node->right.get(), recDepParams, recDepLets, craftTimeIsRecDep,
            machineEnv, optionIsDynamic);
        if (rhs && rhs->kind == expr::AstKind::BoolLit) {
            if (node->binary_op == expr::BinaryOpKind::And && rhs->bool_value) {
                return lhs; // X && true -> X
            }
            if (node->binary_op == expr::BinaryOpKind::Or && !rhs->bool_value) {
                return lhs; // X || false -> X
            }
        }
        auto out = std::make_unique<expr::AstNode>();
        out->kind = node->kind;
        out->binary_op = node->binary_op;
        out->resolved_type = node->resolved_type;
        out->left = std::move(lhs);
        out->right = std::move(rhs);
        return out;
    }

    if (node->kind == expr::AstKind::UnaryOp && node->unary_op == expr::UnaryOpKind::Not) {
        auto sub = specializeAstForMachine(
            node->left.get(), recDepParams, recDepLets, craftTimeIsRecDep,
            machineEnv, optionIsDynamic);
        if (sub && sub->kind == expr::AstKind::BoolLit) {
            sub->bool_value = !sub->bool_value;
            return sub;
        }
        auto out = std::make_unique<expr::AstNode>();
        out->kind = node->kind;
        out->unary_op = node->unary_op;
        out->resolved_type = node->resolved_type;
        out->left = std::move(sub);
        return out;
    }

    auto out = std::make_unique<expr::AstNode>();
    out->kind = node->kind;
    out->line = node->line;
    out->column = node->column;
    out->number_value = node->number_value;
    out->bool_value = node->bool_value;
    out->string_value = node->string_value;
    out->name = node->name;
    out->unary_op = node->unary_op;
    out->binary_op = node->binary_op;
    out->field_line = node->field_line;
    out->field_column = node->field_column;
    out->resolved_type = node->resolved_type;
    out->access_kind = node->access_kind;
    out->resolved_key = node->resolved_key;
    out->builtin_func = node->builtin_func;
    if (node->left) {
        out->left = specializeAstForMachine(
            node->left.get(), recDepParams, recDepLets, craftTimeIsRecDep,
            machineEnv, optionIsDynamic);
    }
    if (node->right) {
        out->right = specializeAstForMachine(
            node->right.get(), recDepParams, recDepLets, craftTimeIsRecDep,
            machineEnv, optionIsDynamic);
    }
    if (!node->args.empty()) {
        out->args.reserve(node->args.size());
        for (const auto& arg : node->args) {
            out->args.push_back(specializeAstForMachine(
                arg.get(), recDepParams, recDepLets, craftTimeIsRecDep,
                machineEnv, optionIsDynamic));
        }
    }
    return out;
}

expr::CompiledExpr buildSpecializedCompiledExpr(
    const expr::CompiledExpr& original,
    const std::unordered_set<std::string>& recDepParams,
    const std::unordered_set<std::string>& recDepLets,
    bool craftTimeIsRecDep,
    const expr::EvalEnv& machineEnv,
    bool optionIsDynamic = true) {
    expr::CompiledExpr spec;
    spec.type = original.type;
    spec.root = specializeAstForMachine(
        original.root.get(), recDepParams, recDepLets, craftTimeIsRecDep,
        machineEnv, optionIsDynamic);
    return spec;
}

bool astIsLiteralConstant(const expr::AstNode* node, expr::EvalValue& outVal) {
    if (node == nullptr) return false;
    if (node->kind == expr::AstKind::NumberLit) {
        outVal = expr::EvalValue::number(node->number_value);
        return true;
    }
    if (node->kind == expr::AstKind::BoolLit) {
        outVal = expr::EvalValue::boolean(node->bool_value);
        return true;
    }
    if (node->kind == expr::AstKind::StringLit) {
        outVal = expr::EvalValue::string(node->string_value);
        return true;
    }
    return false;
}

void collectReferencedParams(
    const expr::CompiledExpr& cexpr,
    std::unordered_set<std::string>& outParams) {
    for (const std::string& pid : cexpr.referenced_params) {
        outParams.insert(pid);
    }
}

void collectReferencedLets(
    const expr::CompiledExpr& cexpr,
    std::unordered_set<std::string>& outLets) {
    for (const std::string& lname : cexpr.referenced_lets) {
        outLets.insert(lname);
    }
}

bool paramUsesRecipeId(const ParameterDef& pdef) {
    auto checkBool = [](const BoolOrExpr& be) {
        return be.is_present && !be.is_literal && astReferencesRecipeId(be.compiled_expr.root.get());
    };
    auto checkScalar = [](const ScalarOrExpr& se) {
        return se.is_present && !se.is_literal && astReferencesRecipeId(se.compiled_expr.root.get());
    };
    return checkBool(pdef.visible_if) || checkBool(pdef.allowed_if) ||
           checkScalar(pdef.min) || checkScalar(pdef.max) || checkScalar(pdef.count);
}

void mergeExtraPortEntry(
    std::vector<EvaluatedExtraPortEntry>& ports,
    const std::string& resourceId,
    bool isInput,
    double amount) {
    for (auto& existing : ports) {
        if (existing.is_input == isInput && existing.resource_id == resourceId) {
            existing.amount_per_craft += amount;
            return;
        }
    }
    ports.push_back(EvaluatedExtraPortEntry{resourceId, isInput, amount});
}

void populateRecipeEnvZeroCopy(const Recipe& recipe, bool copyId, expr::EvalEnv& env) {
    if (copyId) {
        env.recipe.id = recipe.id;
    }
    env.recipe.time = recipe.time_seconds;
    env.recipe.time_raw = recipe.time_raw;
    env.recipe.input_items_total = recipe.input_items_total;
    env.recipe.input_fluids_total = recipe.input_fluids_total;
    env.recipe.output_items_total = recipe.output_items_total;
    env.recipe.output_fluids_total = recipe.output_fluids_total;
    env.recipe.attrs_ptr = &recipe.attrs;
}

} // namespace

std::vector<EvaluatedPort> evaluateNodeExtraPorts(
    const GamePackage& pkg,
    std::string_view machineId,
    std::string_view recipeId,
    const ResolvedGlobals& globals) {
    std::vector<EvaluatedPort> activeExtra;

    const Machine* machine = pkg.findMachine(machineId);
    const Recipe* recipe = pkg.findRecipe(recipeId);
    if (machine == nullptr || recipe == nullptr) {
        return activeExtra;
    }
    const Profile* profile = pkg.findProfile(machine->profile);
    if (profile == nullptr || profile->extra_ports.empty()) {
        return activeExtra;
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
        return activeExtra;
    }
    const CompiledRecipeProfile& crp = *crpPtr;

    const auto& letOrder = crp.has_let_overrides
        ? crp.let_evaluation_order
        : profile->let_evaluation_order;
    const auto& compiledLets = crp.has_let_overrides
        ? crp.compiled_lets
        : profile->compiled_lets;
    const expr::CompiledExpr& ctExpr = crp.craft_time_override.has_value()
        ? *crp.craft_time_override
        : profile->compiled_craft_time;

    // Collect parameters referenced by lets, requires, craft_time, or extra_ports so we can
    // skip unreferenced port-bound resource_choice params (e.g. OreDict ingredient slots).
    std::unordered_set<std::string> referencedParams;
    for (const std::string& lname : letOrder) {
        collectReferencedParams(compiledLets.at(lname), referencedParams);
    }
    for (const auto& req : profile->requires_rules) {
        collectReferencedParams(req.compiled_expr, referencedParams);
    }
    for (const auto& req : crp.extra_requires) {
        collectReferencedParams(req.compiled_expr, referencedParams);
    }
    collectReferencedParams(ctExpr, referencedParams);
    for (const auto& ep : profile->extra_ports) {
        if (ep.enabled.is_present && !ep.enabled.is_literal) {
            collectReferencedParams(ep.enabled.compiled_expr, referencedParams);
        }
        if (ep.resource_param.has_value()) {
            referencedParams.insert(*ep.resource_param);
        }
        if (ep.resource_expr.has_value()) {
            collectReferencedParams(ep.compiled_resource_expr, referencedParams);
        }
        collectReferencedParams(ep.compiled_amount, referencedParams);
    }
    for (const std::string& pid : profile->params) {
        const ParameterDef* pdef = pkg.findParameter(pid);
        if (pdef == nullptr || pdef->is_port_bound) {
            continue;
        }
        if (pdef->visible_if.is_present && !pdef->visible_if.is_literal) {
            collectReferencedParams(pdef->visible_if.compiled_expr, referencedParams);
        }
        if (pdef->allowed_if.is_present && !pdef->allowed_if.is_literal) {
            collectReferencedParams(pdef->allowed_if.compiled_expr, referencedParams);
        }
        if (pdef->min.is_present && !pdef->min.is_literal) {
            collectReferencedParams(pdef->min.compiled_expr, referencedParams);
        }
        if (pdef->max.is_present && !pdef->max.is_literal) {
            collectReferencedParams(pdef->max.compiled_expr, referencedParams);
        }
        if (pdef->count.is_present && !pdef->count.is_literal) {
            collectReferencedParams(pdef->count.compiled_expr, referencedParams);
        }
    }

    expr::EvalEnv env = expr::EvalEnv::withBase(pkg.base_eval_env);
    populateMachineEnv(*machine, env);
    populateRecipeEnvZeroCopy(*recipe, true, env);
    env.globals_ptr = &globals.eval_values;

    const std::unordered_map<std::string, ParamValue> emptyParams;
    std::unordered_set<std::string> warnedGlobals;

    // Step 1: Resolve params (skipping unreferenced port-bound resource_choice params & UI lists)
    for (const std::string& pid : profile->params) {
        const ParameterDef* pdef = pkg.findParameter(pid);
        if (pdef == nullptr) {
            continue;
        }
        if (pdef->is_port_bound && referencedParams.count(pid) == 0) {
            continue;
        }
        SingleParamResolution pres = resolveSingleParamOrGlobal(
            pkg, *pdef, false, recipe, emptyParams,
            globals, warnedGlobals, env, machine->name, recipe->id, nullptr, false);
        if (pres.status == EvalStatus::BLOCKED ||
            pres.status == EvalStatus::ERROR ||
            pres.deferred_by_failed_param) {
            return activeExtra;
        }
        env.params[pid] = std::move(pres.eval_value);
    }

    // Step 2: Evaluate lets
    const bool usePreIdxLets =
        !crp.has_let_overrides &&
        profile->ordered_compiled_lets.size() == letOrder.size();
    for (size_t li = 0; li < letOrder.size(); ++li) {
        const std::string& lname = letOrder[li];
        const expr::CompiledExpr& lexpr =
            (usePreIdxLets && profile->ordered_compiled_lets[li] != nullptr)
                ? *profile->ordered_compiled_lets[li]
                : compiledLets.at(lname);
        if (hasFailedReferencedGlobal(lexpr, globals)) {
            return activeExtra;
        }
        expr::EvalResult lres = expr::evaluate(lexpr, env);
        if (!lres.ok) {
            return activeExtra;
        }
        env.lets[lname] = std::move(lres.value);
    }

    // Step 3: Evaluate requires
    for (const auto& req : profile->requires_rules) {
        if (hasFailedReferencedGlobal(req.compiled_expr, globals)) {
            return activeExtra;
        }
        expr::EvalResult rres = expr::evaluate(req.compiled_expr, env);
        if (!rres.ok || !rres.value.asBool()) {
            return activeExtra;
        }
    }
    for (const auto& req : crp.extra_requires) {
        if (hasFailedReferencedGlobal(req.compiled_expr, globals)) {
            return activeExtra;
        }
        expr::EvalResult rres = expr::evaluate(req.compiled_expr, env);
        if (!rres.ok || !rres.value.asBool()) {
            return activeExtra;
        }
    }

    // Step 4: Evaluate craft_time
    if (hasFailedReferencedGlobal(ctExpr, globals)) {
        return activeExtra;
    }
    {
        expr::EvalResult ctRes = expr::evaluate(ctExpr, env);
        if (!ctRes.ok) {
            return activeExtra;
        }
        const double ct = ctRes.value.asNumber();
        if (!std::isfinite(ct) || ct <= 0.0) {
            return activeExtra;
        }
        env.craft_time = expr::normalizeZero(ct);
    }

    // Step 6: Evaluate extra_ports
    activeExtra.reserve(profile->extra_ports.size());
    for (const ExtraPortDef& ep : profile->extra_ports) {
        bool epEnabled = true;
        if (ep.enabled.is_present) {
            if (ep.enabled.is_literal) {
                epEnabled = ep.enabled.literal_value;
            } else {
                if (hasFailedReferencedGlobal(ep.enabled.compiled_expr, globals)) {
                    activeExtra.clear();
                    return activeExtra;
                }
                expr::EvalResult eres = expr::evaluate(ep.enabled.compiled_expr, env);
                if (!eres.ok) {
                    activeExtra.clear();
                    return activeExtra;
                }
                epEnabled = eres.value.asBool();
            }
        }
        if (!epEnabled) {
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
            if (hasFailedReferencedGlobal(ep.compiled_resource_expr, globals)) {
                activeExtra.clear();
                return activeExtra;
            }
            expr::EvalResult rres = expr::evaluate(ep.compiled_resource_expr, env);
            if (!rres.ok) {
                activeExtra.clear();
                return activeExtra;
            }
            if (rres.value.isString()) {
                resolvedRes = rres.value.asString();
            } else if (rres.value.isResource() && rres.value.asResource().id.has_value()) {
                resolvedRes = *rres.value.asResource().id;
            }
        }

        if (resolvedRes.empty()) {
            continue;
        }
        if (pkg.findResource(resolvedRes) == nullptr) {
            activeExtra.clear();
            return activeExtra;
        }

        if (hasFailedReferencedGlobal(ep.compiled_amount, globals)) {
            activeExtra.clear();
            return activeExtra;
        }
        expr::EvalResult ares = expr::evaluate(ep.compiled_amount, env);
        if (!ares.ok) {
            activeExtra.clear();
            return activeExtra;
        }
        const double amt = ares.value.asNumber();
        if (!std::isfinite(amt) || amt < -1e-9) {
            activeExtra.clear();
            return activeExtra;
        }
        if (amt > 1e-9) {
            activeExtra.push_back(EvaluatedPort{
                ep.slot_key,
                0,
                ep.dir,
                std::move(resolvedRes),
                true,
                expr::normalizeZero(amt)
            });
        }
    }

    return activeExtra;
}

void evaluateMachineExtraPortsBatch(
    const GamePackage& pkg,
    const Machine& machine,
    std::span<const uint32_t> recipeIndices,
    const ResolvedGlobals& globals,
    const EntityVisibility* visibility,
    const std::function<void(uint32_t recipeIdx, const std::vector<EvaluatedExtraPortEntry>&)>&
        onRecipeExtraPorts,
    const std::unordered_map<std::string, ParamValue>* paramOverrides) {
    if (recipeIndices.empty()) {
        return;
    }
    const Profile* profile = pkg.findProfile(machine.profile);
    if (profile == nullptr || profile->extra_ports.empty()) {
        return;
    }

    const bool hasVis = (visibility != nullptr && !visibility->all_visible);
    std::vector<EvaluatedExtraPortEntry> machPorts;
    machPorts.reserve(profile->extra_ports.size());

    const std::unordered_map<std::string, ParamValue> emptyParams;
    const auto& effectiveParams = (paramOverrides != nullptr) ? *paramOverrides : emptyParams;

    auto evalSingleRecipeFallback = [&](uint32_t recipeIdx, const Recipe& recipe) {
        if (effectiveParams.empty()) {
            const auto active = evaluateNodeExtraPorts(pkg, machine.id, recipe.id, globals);
            if (active.empty()) {
                return;
            }
            machPorts.clear();
            for (const auto& ep : active) {
                mergeExtraPortEntry(machPorts, ep.resource, ep.dir != "out", ep.amount_per_craft);
            }
        } else {
            const NodeEval ne = evaluateNode(
                pkg, machine.id, recipe.id, effectiveParams, globals, {}, /*collectUi=*/false);
            if (ne.status == EvalStatus::ERROR || ne.status == EvalStatus::BLOCKED) {
                return;
            }
            machPorts.clear();
            for (const auto& ep : ne.ports) {
                if (!ep.active || ep.resource.empty()) continue;
                if (ep.slot_key.rfind("xin:", 0) != 0 && ep.slot_key.rfind("xout:", 0) != 0) continue;
                mergeExtraPortEntry(machPorts, ep.resource, ep.dir != "out", ep.amount_per_craft);
            }
        }
        if (!machPorts.empty()) {
            onRecipeExtraPorts(recipeIdx, machPorts);
        }
    };

    auto evalOverridesOnly = [&]() {
        for (uint32_t recipeIdx : recipeIndices) {
            if (recipeIdx >= pkg.recipes.size()) continue;
            if (hasVis && !visibility->isRecipeVisible(recipeIdx)) continue;
            const Recipe& recipe = pkg.recipes[recipeIdx];
            if (recipe.compiled_by_profile.empty()) continue;
            auto crpIt = recipe.compiled_by_profile.find(profile->id);
            if (crpIt == recipe.compiled_by_profile.end()) continue;
            const CompiledRecipeProfile& crp = crpIt->second;
            if (!crp.has_let_overrides && !crp.craft_time_override.has_value() &&
                crp.extra_requires.empty()) {
                continue;
            }
            evalSingleRecipeFallback(recipeIdx, recipe);
        }
    };

    // 1. Initialize one machine-level EvalEnv and pre-evaluate all recipe-invariant params/lets.
    expr::EvalEnv machineEnv = expr::EvalEnv::withBase(pkg.base_eval_env);
    populateMachineEnv(machine, machineEnv);
    machineEnv.globals_ptr = &globals.eval_values;

    std::unordered_set<std::string> warnedGlobals;
    std::unordered_set<std::string> recDepParams;
    std::unordered_set<std::string> recDepLets;
    std::vector<const ParameterDef*> recDepParamDefs;

    for (const std::string& pid : profile->params) {
        const ParameterDef* pdef = pkg.findParameter(pid);
        if (pdef == nullptr) {
            continue;
        }
        const bool isRecDep =
            pdef->is_port_bound ||
            pdef->uses_port_in_static ||
            boolOrExprDependsOnRecipe(pdef->visible_if, recDepParams, recDepLets, false) ||
            boolOrExprDependsOnRecipe(pdef->allowed_if, recDepParams, recDepLets, false) ||
            scalarOrExprDependsOnRecipe(pdef->min, recDepParams, recDepLets) ||
            scalarOrExprDependsOnRecipe(pdef->max, recDepParams, recDepLets) ||
            scalarOrExprDependsOnRecipe(pdef->count, recDepParams, recDepLets);
        if (isRecDep) {
            recDepParams.insert(pid);
            recDepParamDefs.push_back(pdef);
            continue;
        }
        SingleParamResolution pres = resolveSingleParamOrGlobal(
            pkg, *pdef, false, nullptr, effectiveParams,
            globals, warnedGlobals, machineEnv, machine.name, {}, nullptr, false);
        if (pres.status == EvalStatus::BLOCKED ||
            pres.status == EvalStatus::ERROR ||
            pres.deferred_by_failed_param) {
            // Machine-invariant param failed: no recipe on this machine can succeed.
            return;
        }
        machineEnv.params[pid] = std::move(pres.eval_value);
    }

    std::unordered_map<std::string, expr::CompiledExpr> specializedLets;
    for (const std::string& lname : profile->let_evaluation_order) {
        const expr::CompiledExpr& lexpr = profile->compiled_lets.at(lname);
        if (hasFailedReferencedGlobal(lexpr, globals)) {
            if (!compiledDependsOnRecipe(lexpr, recDepParams, recDepLets, false)) {
                evalOverridesOnly();
                return;
            }
            recDepLets.insert(lname);
            continue;
        }
        if (!compiledDependsOnRecipe(lexpr, recDepParams, recDepLets, false)) {
            expr::EvalResult lres = expr::evaluate(lexpr, machineEnv);
            if (!lres.ok) {
                evalOverridesOnly();
                return;
            }
            machineEnv.lets[lname] = std::move(lres.value);
            continue;
        }
        // Partially evaluate against machineEnv; if dead-branch elimination collapses it to a
        // scalar constant (e.g. `if(uses_heat, ..., 1)` when `uses_heat == false`), bind it as
        // machine-invariant so downstream lets/requires fold further!
        expr::CompiledExpr spec = buildSpecializedCompiledExpr(
            lexpr, recDepParams, recDepLets, false, machineEnv, true);
        expr::EvalValue foldedVal;
        if (astIsLiteralConstant(spec.root.get(), foldedVal)) {
            machineEnv.lets[lname] = std::move(foldedVal);
            continue;
        }
        recDepLets.insert(lname);
        specializedLets.emplace(lname, std::move(spec));
    }

    std::vector<const RequireRule*> recDepRequires;
    std::vector<expr::CompiledExpr> specializedRequires;
    for (const RequireRule& req : profile->requires_rules) {
        if (hasFailedReferencedGlobal(req.compiled_expr, globals)) {
            evalOverridesOnly();
            return;
        }
        if (!compiledDependsOnRecipe(req.compiled_expr, recDepParams, recDepLets, false)) {
            expr::EvalResult rres = expr::evaluate(req.compiled_expr, machineEnv);
            if (!rres.ok || !rres.value.asBool()) {
                evalOverridesOnly();
                return;
            }
            continue;
        }
        expr::CompiledExpr spec = buildSpecializedCompiledExpr(
            req.compiled_expr, recDepParams, recDepLets, false, machineEnv, true);
        expr::EvalValue foldedVal;
        if (astIsLiteralConstant(spec.root.get(), foldedVal) && foldedVal.isBool()) {
            if (!foldedVal.asBool()) {
                evalOverridesOnly();
                return;
            }
            continue; // Always satisfied for this machine!
        }
        recDepRequires.push_back(&req);
        specializedRequires.push_back(std::move(spec));
    }

    bool craftTimeIsRecDep =
        compiledDependsOnRecipe(profile->compiled_craft_time, recDepParams, recDepLets, false);
    expr::CompiledExpr specializedCraftTime;
    if (hasFailedReferencedGlobal(profile->compiled_craft_time, globals)) {
        evalOverridesOnly();
        return;
    }
    if (!craftTimeIsRecDep) {
        expr::EvalResult ctRes = expr::evaluate(profile->compiled_craft_time, machineEnv);
        if (!ctRes.ok) {
            evalOverridesOnly();
            return;
        }
        const double ct = ctRes.value.asNumber();
        if (!std::isfinite(ct) || ct <= 0.0) {
            evalOverridesOnly();
            return;
        }
        machineEnv.craft_time = expr::normalizeZero(ct);
    } else {
        specializedCraftTime = buildSpecializedCompiledExpr(
            profile->compiled_craft_time, recDepParams, recDepLets, false, machineEnv, true);
        expr::EvalValue foldedCt;
        if (astIsLiteralConstant(specializedCraftTime.root.get(), foldedCt) && foldedCt.isNumber()) {
            const double ct = foldedCt.asNumber();
            if (!std::isfinite(ct) || ct <= 0.0) {
                evalOverridesOnly();
                return;
            }
            machineEnv.craft_time = expr::normalizeZero(ct);
            craftTimeIsRecDep = false;
        }
    }

    // 2. Analyze profile extra_ports at the machine level to prune provably-disabled ports
    //    and pre-resolve machine-constant resources / amounts.
    struct ExtraPortPlan {
        const ExtraPortDef* def = nullptr;
        bool is_input = true;
        bool enabled_always_true = false;
        bool has_fixed_resource = false;
        std::string fixed_resource;
        bool resource_expr_failed_global = false;
        bool has_fixed_amount = false;
        double fixed_amount = 0.0;
        bool amount_failed_global = false;
    };
    std::vector<ExtraPortPlan> activePlans;
    activePlans.reserve(profile->extra_ports.size());

    for (const ExtraPortDef& ep : profile->extra_ports) {
        bool enabledAlwaysTrue = true;
        if (ep.enabled.is_present) {
            if (ep.enabled.is_literal) {
                if (!ep.enabled.literal_value) {
                    continue;
                }
                enabledAlwaysTrue = true;
            } else {
                if (hasFailedReferencedGlobal(ep.enabled.compiled_expr, globals)) {
                    // evaluateNode locks all ports inactive when any extra_port.enabled hits a failed global.
                    evalOverridesOnly();
                    return;
                }
                if (!canBoolAstBeTrueForMachine(
                        ep.enabled.compiled_expr.root.get(),
                        recDepParams, recDepLets, craftTimeIsRecDep, machineEnv)) {
                    continue;
                }
                if (!compiledDependsOnRecipe(
                        ep.enabled.compiled_expr, recDepParams, recDepLets, craftTimeIsRecDep)) {
                    // Already evaluated true via canBoolAstBeTrueForMachine.
                    enabledAlwaysTrue = true;
                } else {
                    enabledAlwaysTrue = false;
                }
            }
        }

        ExtraPortPlan plan;
        plan.def = &ep;
        plan.is_input = (ep.dir != "out");
        plan.enabled_always_true = enabledAlwaysTrue;

        if (ep.resource.has_value()) {
            if (ep.resource->empty()) {
                continue;
            }
            if (pkg.findResource(*ep.resource) == nullptr) {
                if (enabledAlwaysTrue) {
                    evalOverridesOnly();
                    return;
                }
            } else {
                plan.has_fixed_resource = true;
                plan.fixed_resource = *ep.resource;
            }
        } else if (ep.resource_param.has_value() && recDepParams.count(*ep.resource_param) == 0) {
            std::string resolved;
            auto pit = machineEnv.params.find(*ep.resource_param);
            if (pit != machineEnv.params.end() && pit->second.isResource() &&
                pit->second.asResource().id.has_value()) {
                resolved = *pit->second.asResource().id;
            }
            if (resolved.empty()) {
                continue;
            }
            if (pkg.findResource(resolved) == nullptr) {
                if (enabledAlwaysTrue) {
                    evalOverridesOnly();
                    return;
                }
            } else {
                plan.has_fixed_resource = true;
                plan.fixed_resource = std::move(resolved);
            }
        } else if (ep.resource_expr.has_value()) {
            plan.resource_expr_failed_global =
                hasFailedReferencedGlobal(ep.compiled_resource_expr, globals);
            if (!plan.resource_expr_failed_global &&
                !compiledDependsOnRecipe(
                    ep.compiled_resource_expr, recDepParams, recDepLets, craftTimeIsRecDep)) {
                expr::EvalResult rres = expr::evaluate(ep.compiled_resource_expr, machineEnv);
                if (!rres.ok) {
                    if (enabledAlwaysTrue) {
                        evalOverridesOnly();
                        return;
                    }
                } else {
                    std::string resolved;
                    if (rres.value.isString()) {
                        resolved = rres.value.asString();
                    } else if (rres.value.isResource() && rres.value.asResource().id.has_value()) {
                        resolved = *rres.value.asResource().id;
                    }
                    if (resolved.empty()) {
                        continue;
                    }
                    if (pkg.findResource(resolved) != nullptr) {
                        plan.has_fixed_resource = true;
                        plan.fixed_resource = std::move(resolved);
                    }
                }
            }
        }

        plan.amount_failed_global = hasFailedReferencedGlobal(ep.compiled_amount, globals);
        if (!plan.amount_failed_global &&
            !compiledDependsOnRecipe(
                ep.compiled_amount, recDepParams, recDepLets, craftTimeIsRecDep)) {
            expr::EvalResult ares = expr::evaluate(ep.compiled_amount, machineEnv);
            if (!ares.ok) {
                if (enabledAlwaysTrue) {
                    evalOverridesOnly();
                    return;
                }
            } else {
                const double amt = ares.value.asNumber();
                if (!std::isfinite(amt) || amt < -1e-9) {
                    if (enabledAlwaysTrue) {
                        evalOverridesOnly();
                        return;
                    }
                } else if (amt <= 1e-9) {
                    // Always zero / inactive.
                    continue;
                } else {
                    plan.has_fixed_amount = true;
                    plan.fixed_amount = expr::normalizeZero(amt);
                }
            }
        }

        activePlans.push_back(std::move(plan));
    }

    if (activePlans.empty()) {
        // Fast path: no extra_ports can be active for non-overriding recipes on this machine.
        evalOverridesOnly();
        return;
    }

    // 3. Backward dependency slice: evaluate only the recipe-dependent lets & params needed by
    //    requires, craft_time, non-port-bound params, and potentially active extra_ports.
    std::unordered_set<std::string> neededLets;
    std::unordered_set<std::string> neededPortBoundParams;

    auto seedExpr = [&](const expr::CompiledExpr& cexpr) {
        collectReferencedLets(cexpr, neededLets);
        collectReferencedParams(cexpr, neededPortBoundParams);
    };

    for (const RequireRule* req : recDepRequires) {
        seedExpr(req->compiled_expr);
    }
    if (craftTimeIsRecDep) {
        seedExpr(profile->compiled_craft_time);
    }
    for (const auto& plan : activePlans) {
        const ExtraPortDef& ep = *plan.def;
        if (!plan.enabled_always_true && ep.enabled.is_present && !ep.enabled.is_literal) {
            seedExpr(ep.enabled.compiled_expr);
        }
        if (!plan.has_fixed_resource) {
            if (ep.resource_param.has_value()) {
                neededPortBoundParams.insert(*ep.resource_param);
            } else if (ep.resource_expr.has_value()) {
                seedExpr(ep.compiled_resource_expr);
            }
        }
        if (!plan.has_fixed_amount) {
            seedExpr(ep.compiled_amount);
        }
    }

    // Transitive closure over profile->let_evaluation_order (walk backwards so a single pass suffices).
    for (auto it = profile->let_evaluation_order.rbegin();
         it != profile->let_evaluation_order.rend();
         ++it) {
        if (neededLets.count(*it) == 0) {
            continue;
        }
        const expr::CompiledExpr& lexpr = profile->compiled_lets.at(*it);
        collectReferencedLets(lexpr, neededLets);
        collectReferencedParams(lexpr, neededPortBoundParams);
    }

    // Also include any port-bound params referenced by non-port-bound recipe-dependent params.
    for (const ParameterDef* pdef : recDepParamDefs) {
        if (pdef->is_port_bound) {
            continue;
        }
        if (pdef->visible_if.is_present && !pdef->visible_if.is_literal) {
            collectReferencedParams(pdef->visible_if.compiled_expr, neededPortBoundParams);
        }
        if (pdef->allowed_if.is_present && !pdef->allowed_if.is_literal) {
            collectReferencedParams(pdef->allowed_if.compiled_expr, neededPortBoundParams);
        }
        if (pdef->min.is_present && !pdef->min.is_literal) {
            collectReferencedParams(pdef->min.compiled_expr, neededPortBoundParams);
        }
        if (pdef->max.is_present && !pdef->max.is_literal) {
            collectReferencedParams(pdef->max.compiled_expr, neededPortBoundParams);
        }
        if (pdef->count.is_present && !pdef->count.is_literal) {
            collectReferencedParams(pdef->count.compiled_expr, neededPortBoundParams);
        }
    }

    // Pre-insert slots in evalEnv.params and evalEnv.lets so the per-recipe inner loop performs
    // zero map insertions or hash lookups when updating values.
    struct ParamStep {
        const ParameterDef* pdef = nullptr;
        expr::EvalValue* slot = nullptr;
        bool fast_enum = false;
        bool enum_default_is_null = false;
        bool has_enum_default_candidate = false;
        expr::EvalValue enum_default_val;
        expr::EvalValue enum_null_val;
        std::vector<expr::EvalValue> enum_candidates;
        expr::CompiledExpr specialized_allowed_if;
    };
    struct LetStep {
        expr::CompiledExpr expr;
        expr::EvalValue* slot = nullptr;
    };
    struct PlanRuntime {
        const ExtraPortDef* def = nullptr;
        bool is_input = true;
        bool enabled_always_true = false;
        expr::CompiledExpr specialized_enabled;
        bool has_fixed_resource = false;
        std::string fixed_resource;
        bool resource_expr_failed_global = false;
        expr::CompiledExpr specialized_resource_expr;
        bool has_fixed_amount = false;
        double fixed_amount = 0.0;
        bool amount_failed_global = false;
        expr::CompiledExpr specialized_amount;
    };

    std::vector<ParamStep> paramSteps;
    std::vector<LetStep> letSteps;
    std::vector<PlanRuntime> planRuntimes;
    planRuntimes.reserve(activePlans.size());
    bool needsRecipeId = false;

    for (const auto& plan : activePlans) {
        const ExtraPortDef& ep = *plan.def;
        PlanRuntime rt;
        rt.def = plan.def;
        rt.is_input = plan.is_input;
        rt.enabled_always_true = plan.enabled_always_true;
        if (!rt.enabled_always_true && ep.enabled.is_present && !ep.enabled.is_literal) {
            rt.specialized_enabled = buildSpecializedCompiledExpr(
                ep.enabled.compiled_expr, recDepParams, recDepLets, craftTimeIsRecDep, machineEnv);
            if (!needsRecipeId && astReferencesRecipeId(rt.specialized_enabled.root.get())) {
                needsRecipeId = true;
            }
        }
        rt.has_fixed_resource = plan.has_fixed_resource;
        rt.fixed_resource = plan.fixed_resource;
        rt.resource_expr_failed_global = plan.resource_expr_failed_global;
        if (!rt.has_fixed_resource && ep.resource_expr.has_value() && !rt.resource_expr_failed_global) {
            rt.specialized_resource_expr = buildSpecializedCompiledExpr(
                ep.compiled_resource_expr, recDepParams, recDepLets, craftTimeIsRecDep, machineEnv);
            if (!needsRecipeId && astReferencesRecipeId(rt.specialized_resource_expr.root.get())) {
                needsRecipeId = true;
            }
        }
        rt.has_fixed_amount = plan.has_fixed_amount;
        rt.fixed_amount = plan.fixed_amount;
        rt.amount_failed_global = plan.amount_failed_global;
        if (!rt.has_fixed_amount && !rt.amount_failed_global) {
            rt.specialized_amount = buildSpecializedCompiledExpr(
                ep.compiled_amount, recDepParams, recDepLets, craftTimeIsRecDep, machineEnv);
            if (!needsRecipeId && astReferencesRecipeId(rt.specialized_amount.root.get())) {
                needsRecipeId = true;
            }
        }
        planRuntimes.push_back(std::move(rt));
    }

    // Build fast Enum parameter steps while machineEnv is still populated with invariant values.
    std::vector<ParamStep> pendingParamSteps;
    pendingParamSteps.reserve(recDepParamDefs.size());
    for (const ParameterDef* pdef : recDepParamDefs) {
        if (pdef->is_port_bound && neededPortBoundParams.count(pdef->id) == 0) {
            continue;
        }
        ParamStep pstep;
        pstep.pdef = pdef;
        const bool alwaysVisible =
            !pdef->visible_if.is_present ||
            (pdef->visible_if.is_literal && pdef->visible_if.literal_value);
        if (alwaysVisible &&
            pdef->type == ParameterType::Enum &&
            pdef->allowed_if.is_present && !pdef->allowed_if.is_literal &&
            !hasFailedReferencedGlobal(pdef->allowed_if.compiled_expr, globals)) {
            if (const OptionSet* os = pkg.findOptionSet(pdef->option_set)) {
                pstep.specialized_allowed_if = buildSpecializedCompiledExpr(
                    pdef->allowed_if.compiled_expr, recDepParams, recDepLets, false, machineEnv, true);
                pstep.enum_null_val = expr::EvalValue::option(pdef->option_set, std::nullopt);
                pstep.enum_candidates.reserve(os->options.size());

                // Prune enum options that are provably disallowed for this machine (e.g. tiers
                // outside [machine.min_tier, machine.max_tier]) once per machine.
                std::string defaultKey;
                if (pdef->has_default) {
                    if (pdef->default_value.isNull()) {
                        pstep.enum_default_is_null = true;
                    } else if (pdef->default_value.isString()) {
                        defaultKey = pdef->default_value.asString();
                    }
                }
                for (const auto& opt : os->options) {
                    expr::EvalValue candVal = expr::EvalValue::option(pdef->option_set, opt.key);
                    machineEnv.option_value = candVal;
                    const bool possible = canBoolAstBeTrueForMachine(
                        pstep.specialized_allowed_if.root.get(),
                        recDepParams, recDepLets, false, machineEnv, /*optionIsDynamic=*/false);
                    machineEnv.option_value = std::nullopt;
                    if (!possible) {
                        continue;
                    }
                    if (!defaultKey.empty() && opt.key == defaultKey) {
                        pstep.has_enum_default_candidate = true;
                        pstep.enum_default_val = candVal;
                    }
                    pstep.enum_candidates.push_back(std::move(candVal));
                }
                pstep.fast_enum = true;
                if (!needsRecipeId && astReferencesRecipeId(pstep.specialized_allowed_if.root.get())) {
                    needsRecipeId = true;
                }
            }
        }
        if (!pstep.fast_enum && !needsRecipeId && paramUsesRecipeId(*pdef)) {
            needsRecipeId = true;
        }
        pendingParamSteps.push_back(std::move(pstep));
    }

    expr::EvalEnv evalEnv = std::move(machineEnv);

    paramSteps.reserve(pendingParamSteps.size());
    for (auto& pstep : pendingParamSteps) {
        auto [it, _] = evalEnv.params.emplace(pstep.pdef->id, expr::EvalValue::number(0.0));
        pstep.slot = &it->second;
        paramSteps.push_back(std::move(pstep));
    }

    for (const std::string& lname : profile->let_evaluation_order) {
        if (recDepLets.count(lname) == 0 || neededLets.count(lname) == 0) {
            continue;
        }
        const expr::CompiledExpr& lexpr = profile->compiled_lets.at(lname);
        if (hasFailedReferencedGlobal(lexpr, globals)) {
            evalOverridesOnly();
            return;
        }
        auto [it, _] = evalEnv.lets.emplace(lname, expr::EvalValue::number(0.0));
        auto specIt = specializedLets.find(lname);
        expr::CompiledExpr chosenExpr =
            (specIt != specializedLets.end()) ? std::move(specIt->second) : lexpr;
        if (!needsRecipeId && astReferencesRecipeId(chosenExpr.root.get())) {
            needsRecipeId = true;
        }
        letSteps.push_back(LetStep{std::move(chosenExpr), &it->second});
    }

    if (!needsRecipeId) {
        for (const auto& sreq : specializedRequires) {
            if (astReferencesRecipeId(sreq.root.get())) {
                needsRecipeId = true;
                break;
            }
        }
    }
    if (!needsRecipeId && craftTimeIsRecDep &&
        astReferencesRecipeId(specializedCraftTime.root.get())) {
        needsRecipeId = true;
    }

    // 4. Inner hot loop over recipes compatible with this machine.
    for (uint32_t recipeIdx : recipeIndices) {
        if (recipeIdx >= pkg.recipes.size()) continue;
        if (hasVis && !visibility->isRecipeVisible(recipeIdx)) continue;
        const Recipe& recipe = pkg.recipes[recipeIdx];

        if (!recipe.compiled_by_profile.empty()) {
            auto crpIt = recipe.compiled_by_profile.find(profile->id);
            if (crpIt != recipe.compiled_by_profile.end()) {
                const CompiledRecipeProfile& crp = crpIt->second;
                if (crp.has_let_overrides || crp.craft_time_override.has_value() ||
                    !crp.extra_requires.empty()) {
                    evalSingleRecipeFallback(recipeIdx, recipe);
                    continue;
                }
            }
        }

        populateRecipeEnvZeroCopy(recipe, needsRecipeId, evalEnv);

        bool recipeOk = true;
        for (const auto& pstep : paramSteps) {
            if (pstep.fast_enum) {
                bool found = false;
                if (pstep.enum_default_is_null && pstep.pdef->allow_none) {
                    *pstep.slot = pstep.enum_null_val;
                    found = true;
                } else if (pstep.has_enum_default_candidate) {
                    evalEnv.option_value = pstep.enum_default_val;
                    expr::EvalResult ares = expr::evaluate(pstep.specialized_allowed_if, evalEnv);
                    evalEnv.option_value = std::nullopt;
                    if (!ares.ok) {
                        recipeOk = false;
                        break;
                    }
                    if (ares.value.asBool()) {
                        *pstep.slot = pstep.enum_default_val;
                        found = true;
                    }
                }
                if (!found) {
                    for (const auto& candVal : pstep.enum_candidates) {
                        evalEnv.option_value = candVal;
                        expr::EvalResult ares = expr::evaluate(pstep.specialized_allowed_if, evalEnv);
                        evalEnv.option_value = std::nullopt;
                        if (!ares.ok) {
                            recipeOk = false;
                            break;
                        }
                        if (ares.value.asBool()) {
                            *pstep.slot = candVal;
                            found = true;
                            break;
                        }
                    }
                }
                if (!recipeOk) {
                    break;
                }
                if (!found) {
                    if (pstep.pdef->allow_none) {
                        *pstep.slot = pstep.enum_null_val;
                    } else {
                        recipeOk = false;
                        break;
                    }
                }
                continue;
            }
            SingleParamResolution pres = resolveSingleParamOrGlobal(
                pkg, *pstep.pdef, false, &recipe, effectiveParams,
                globals, warnedGlobals, evalEnv, machine.name,
                needsRecipeId ? std::string_view(recipe.id) : std::string_view{},
                nullptr, false);
            if (pres.status == EvalStatus::BLOCKED ||
                pres.status == EvalStatus::ERROR ||
                pres.deferred_by_failed_param) {
                recipeOk = false;
                break;
            }
            *pstep.slot = std::move(pres.eval_value);
        }
        if (!recipeOk) continue;

        for (const auto& lstep : letSteps) {
            expr::EvalResult lres = expr::evaluate(lstep.expr, evalEnv);
            if (!lres.ok) {
                recipeOk = false;
                break;
            }
            *lstep.slot = std::move(lres.value);
        }
        if (!recipeOk) continue;

        for (const auto& sreq : specializedRequires) {
            expr::EvalResult rres = expr::evaluate(sreq, evalEnv);
            if (!rres.ok || !rres.value.asBool()) {
                recipeOk = false;
                break;
            }
        }
        if (!recipeOk) continue;

        if (craftTimeIsRecDep) {
            expr::EvalResult ctRes = expr::evaluate(specializedCraftTime, evalEnv);
            if (!ctRes.ok) continue;
            const double ct = ctRes.value.asNumber();
            if (!std::isfinite(ct) || ct <= 0.0) continue;
            evalEnv.craft_time = expr::normalizeZero(ct);
        }

        machPorts.clear();
        bool extraPortsFatal = false;
        for (const auto& plan : planRuntimes) {
            const ExtraPortDef& ep = *plan.def;
            if (!plan.enabled_always_true) {
                expr::EvalResult eres = expr::evaluate(plan.specialized_enabled, evalEnv);
                if (!eres.ok) {
                    extraPortsFatal = true;
                    break;
                }
                if (!eres.value.asBool()) {
                    continue;
                }
            }

            const std::string* resPtr = nullptr;
            std::string dynamicRes;
            if (plan.has_fixed_resource) {
                resPtr = &plan.fixed_resource;
            } else {
                if (ep.resource.has_value()) {
                    dynamicRes = *ep.resource;
                } else if (ep.resource_param.has_value()) {
                    auto pit = evalEnv.params.find(*ep.resource_param);
                    if (pit != evalEnv.params.end() && pit->second.isResource() &&
                        pit->second.asResource().id.has_value()) {
                        dynamicRes = *pit->second.asResource().id;
                    }
                } else if (ep.resource_expr.has_value()) {
                    if (plan.resource_expr_failed_global) {
                        extraPortsFatal = true;
                        break;
                    }
                    expr::EvalResult rres = expr::evaluate(plan.specialized_resource_expr, evalEnv);
                    if (!rres.ok) {
                        extraPortsFatal = true;
                        break;
                    }
                    if (rres.value.isString()) {
                        dynamicRes = rres.value.asString();
                    } else if (rres.value.isResource() && rres.value.asResource().id.has_value()) {
                        dynamicRes = *rres.value.asResource().id;
                    }
                }
                if (dynamicRes.empty()) {
                    continue;
                }
                if (pkg.findResource(dynamicRes) == nullptr) {
                    extraPortsFatal = true;
                    break;
                }
                resPtr = &dynamicRes;
            }

            double amt = 0.0;
            if (plan.has_fixed_amount) {
                amt = plan.fixed_amount;
            } else {
                if (plan.amount_failed_global) {
                    extraPortsFatal = true;
                    break;
                }
                expr::EvalResult ares = expr::evaluate(plan.specialized_amount, evalEnv);
                if (!ares.ok) {
                    extraPortsFatal = true;
                    break;
                }
                amt = ares.value.asNumber();
                if (!std::isfinite(amt) || amt < -1e-9) {
                    extraPortsFatal = true;
                    break;
                }
                if (amt <= 1e-9) {
                    continue;
                }
                amt = expr::normalizeZero(amt);
            }

            mergeExtraPortEntry(machPorts, *resPtr, plan.is_input, amt);
        }

        if (!extraPortsFatal && !machPorts.empty()) {
            onRecipeExtraPorts(recipeIdx, machPorts);
        }
    }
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
        env.globals_ptr = &activeGlobals->eval_values;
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
    env.globals_ptr = &globals.eval_values;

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
    uint32_t machineIdx,
    const Profile* profile,
    const Recipe& recipe) {
    if (visibility.all_visible) {
        return true;
    }
    if (!visibility.isMachineVisible(machineIdx)) {
        return false;
    }
    if (profile == nullptr || !profile->recipe_visible_if.is_present) {
        return true;
    }
    if (profile->recipe_visible_if.is_literal) {
        return profile->recipe_visible_if.literal_value;
    }
    expr::EvalEnv env = expr::EvalEnv::withBase(pkg.base_eval_env);
    env.globals_ptr = &globals.eval_values;
    populateRecipeEnvZeroCopy(recipe, true, env);
    return evalVisibilityBoolExpr(profile->recipe_visible_if, globals, env);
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
    auto mit = pkg.machine_index.find(machineId);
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
    return isMachineVisibleForRecipe(
        pkg, visibility, globals, static_cast<uint32_t>(mit->second), prof, *rec);
}

std::vector<std::string> filterAllowedOptionKeysForMachine(
    const GamePackage& pkg,
    const Machine& machine,
    const Profile& profile,
    const ParameterDef& pdef,
    const ResolvedGlobals& globals,
    std::span<const std::string> candidateKeys) {
    std::vector<std::string> out;
    if (candidateKeys.empty()) {
        return out;
    }
    if (!pdef.allowed_if.is_present) {
        out.assign(candidateKeys.begin(), candidateKeys.end());
        return out;
    }
    if (pdef.allowed_if.is_literal) {
        if (pdef.allowed_if.literal_value) {
            out.assign(candidateKeys.begin(), candidateKeys.end());
        }
        return out;
    }
    if (!pdef.allowed_if.compiled_expr.isValid() ||
        hasFailedReferencedGlobal(pdef.allowed_if.compiled_expr, globals)) {
        out.assign(candidateKeys.begin(), candidateKeys.end());
        return out;
    }

    expr::EvalEnv machineEnv = expr::EvalEnv::withBase(pkg.base_eval_env);
    populateMachineEnv(machine, machineEnv);
    machineEnv.globals_ptr = &globals.eval_values;

    std::unordered_set<std::string> recDepParams(profile.params.begin(), profile.params.end());
    std::unordered_set<std::string> emptyLets;

    out.reserve(candidateKeys.size());
    for (const std::string& key : candidateKeys) {
        machineEnv.option_value = expr::EvalValue::option(pdef.option_set, key);
        if (canBoolAstBeTrueForMachine(
                pdef.allowed_if.compiled_expr.root.get(),
                recDepParams, emptyLets, /*craftTimeIsRecDep=*/true,
                machineEnv, /*optionIsDynamic=*/false)) {
            out.push_back(key);
        }
    }
    return out;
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
            env.globals_ptr = &activeGlobals->eval_values;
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
        env.globals_ptr = &activeGlobals->eval_values;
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
    env.globals_ptr = &activeGlobals.eval_values;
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
    env.globals_ptr = &activeGlobals.eval_values;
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
    env.globals_ptr = &activeGlobals.eval_values;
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
    env.globals_ptr = &activeGlobals.eval_values;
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
    env.globals_ptr = &activeGlobals.eval_values;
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
    env.globals_ptr = &activeGlobals.eval_values;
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
    env.globals_ptr = &activeGlobals.eval_values;
    expr::EvalResult res = expr::evaluate(visibleIf.compiled_expr, env);
    return res.ok && res.value.isBool() && res.value.asBool();
}

} // namespace gamedata

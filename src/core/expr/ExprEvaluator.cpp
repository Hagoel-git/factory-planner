#include "core/expr/ExprEvaluator.h"

#include <algorithm>
#include <cmath>
#include <sstream>

namespace expr {

namespace {

inline bool checkFastNumber(double v, FastVal& out, std::string& errOut,
                            const char* context_msg = "non-finite numeric result") {
    if (!std::isfinite(v)) {
        errOut = context_msg;
        return false;
    }
    out = FastVal::number(normalizeZero(v));
    return true;
}

EvalValue defaultValueForType(const ExprType& type) {
    switch (type.kind) {
        case ValueKind::Number:
            return EvalValue::number(0.0);
        case ValueKind::Bool:
            return EvalValue::boolean(false);
        case ValueKind::String:
            return EvalValue::string("");
        case ValueKind::Option:
            return EvalValue::option(type.option_set, std::nullopt);
        case ValueKind::Resource:
            return EvalValue::resource(std::nullopt);
        case ValueKind::Slots:
            return EvalValue::slots(type.option_set, {});
        case ValueKind::NumberList:
            return EvalValue::numberList({});
    }
    return EvalValue::number(0.0);
}

inline FastVal evalValueToFastView(const EvalValue& ev) {
    if (ev.isNumber()) return FastVal::number(ev.asNumber());
    if (ev.isBool()) return FastVal::boolean(ev.asBool());
    if (ev.isString()) return FastVal::stringPtr(&ev.asString());
    if (ev.isUnset()) return FastVal::unset();
    return FastVal::boxedPtr(&ev);
}

inline const EvalValue* lookupAttrPtrWithDefault(
    const std::unordered_map<std::string, EvalValue>& attrs,
    const std::unordered_map<std::string, EvalValue>& defaults,
    const std::string& key) {
    auto it = attrs.find(key);
    if (it != attrs.end()) {
        return &it->second;
    }
    auto def_it = defaults.find(key);
    if (def_it != defaults.end()) {
        return &def_it->second;
    }
    return nullptr;
}

const EvalValue* lookupOptionAttrPtr(
    const EvalEnv& env,
    const std::string& option_set_id,
    const std::string& option_key,
    const std::string& attr_name) {
    const EvalEnv& pack = env.packEnv();
    auto set_it = pack.option_sets.find(option_set_id);
    if (set_it != pack.option_sets.end()) {
        auto opt_it = set_it->second.option_attrs.find(option_key);
        if (opt_it != set_it->second.option_attrs.end()) {
            auto attr_it = opt_it->second.find(attr_name);
            if (attr_it != opt_it->second.end()) {
                return &attr_it->second;
            }
        }
        auto def_it = set_it->second.attr_defaults.find(attr_name);
        if (def_it != set_it->second.attr_defaults.end()) {
            return &def_it->second;
        }
    }
    return nullptr;
}

inline FastVal lookupSparseFastAttr(
    const FastVal* entries,
    size_t count,
    const std::vector<FastVal>& defaults,
    int32_t attrId) {
    const uint16_t target = static_cast<uint16_t>(attrId);
    for (size_t i = 0; i < count; ++i) {
        if (entries[i].attr_id == target) {
            return entries[i];
        }
    }
    if (static_cast<size_t>(attrId) < defaults.size()) {
        return defaults[static_cast<size_t>(attrId)];
    }
    return FastVal::unset();
}

inline bool fastValToCheckedOut(const FastVal& fv, FastVal& out, std::string& errOut,
                                const char* nonFiniteMsg) {
    if (fv.kind == FastValKind::Number) {
        return checkFastNumber(fv.d, out, errOut, nonFiniteMsg);
    }
    out = fv;
    return true;
}

inline bool isFastUnset(const FastVal& v) {
    return v.kind == FastValKind::Unset ||
           (v.kind == FastValKind::BoxedPtr && (v.eval_ptr == nullptr || v.eval_ptr->isUnset()));
}

inline bool asFastBool(const FastVal& v) {
    if (v.kind == FastValKind::Bool) return v.b;
    if (v.kind == FastValKind::BoxedPtr && v.eval_ptr != nullptr) return v.eval_ptr->asBool();
    return false;
}

inline const std::string* tryGetFastStringPtr(const FastVal& v) {
    if (v.kind == FastValKind::StringPtr) return v.str_ptr;
    if (v.kind == FastValKind::BoxedPtr && v.eval_ptr != nullptr && v.eval_ptr->isString()) {
        return &v.eval_ptr->asString();
    }
    return nullptr;
}

std::string formatNumberForError(double v) {
    std::ostringstream oss;
    oss << v;
    return oss.str();
}

bool evalEqualityBoxed(const EvalValue& lhs, const EvalValue& rhs) {
    if (lhs.isUnset() || rhs.isUnset()) {
        return lhs.isUnset() && rhs.isUnset();
    }
    if (lhs.isNumber() && rhs.isNumber()) {
        return lhs.asNumber() == rhs.asNumber();
    }
    if (lhs.isBool() && rhs.isBool()) {
        return lhs.asBool() == rhs.asBool();
    }
    if (lhs.isString() && rhs.isString()) {
        return lhs.asString() == rhs.asString();
    }
    if (lhs.isOption() && rhs.isOption()) {
        return lhs.asOption().key == rhs.asOption().key;
    }
    if (lhs.isOption() && rhs.isString()) {
        const auto& k = lhs.asOption().key;
        return k.has_value() && *k == rhs.asString();
    }
    if (lhs.isString() && rhs.isOption()) {
        const auto& k = rhs.asOption().key;
        return k.has_value() && lhs.asString() == *k;
    }
    if (lhs.isResource() && rhs.isResource()) {
        return lhs.asResource().id == rhs.asResource().id;
    }
    if (lhs.isResource() && rhs.isString()) {
        const auto& id = lhs.asResource().id;
        return id.has_value() && *id == rhs.asString();
    }
    if (lhs.isString() && rhs.isResource()) {
        const auto& id = rhs.asResource().id;
        return id.has_value() && lhs.asString() == *id;
    }
    return false;
}

bool evalEqualityFast(const FastVal& lhs, const FastVal& rhs, const PackEvalIndex* pack) {
    if (lhs.kind == FastValKind::Number && rhs.kind == FastValKind::Number) {
        return lhs.d == rhs.d;
    }
    if (lhs.kind == FastValKind::Bool && rhs.kind == FastValKind::Bool) {
        return lhs.b == rhs.b;
    }
    if (lhs.kind == FastValKind::IndexedOption && rhs.kind == FastValKind::IndexedOption) {
        if (lhs.opt.set_idx == rhs.opt.set_idx) {
            return lhs.opt.opt_idx == rhs.opt.opt_idx;
        }
        if (lhs.opt.opt_idx < 0 || rhs.opt.opt_idx < 0) {
            return lhs.opt.opt_idx < 0 && rhs.opt.opt_idx < 0;
        }
        if (pack != nullptr &&
            static_cast<size_t>(lhs.opt.set_idx) < pack->option_sets.size() &&
            static_cast<size_t>(rhs.opt.set_idx) < pack->option_sets.size()) {
            const auto& a = pack->option_sets[static_cast<size_t>(lhs.opt.set_idx)]
                                .option_keys[static_cast<size_t>(lhs.opt.opt_idx)];
            const auto& b = pack->option_sets[static_cast<size_t>(rhs.opt.set_idx)]
                                .option_keys[static_cast<size_t>(rhs.opt.opt_idx)];
            return a == b;
        }
    }
    if (lhs.kind == FastValKind::IndexedResource && rhs.kind == FastValKind::IndexedResource) {
        return lhs.res_idx == rhs.res_idx;
    }
    if (lhs.kind == FastValKind::StringPtr && rhs.kind == FastValKind::StringPtr) {
        if (lhs.str_ptr == rhs.str_ptr) return true;
        return lhs.str_ptr != nullptr && rhs.str_ptr != nullptr && *lhs.str_ptr == *rhs.str_ptr;
    }
    if (lhs.kind == FastValKind::IndexedOption && rhs.kind == FastValKind::StringPtr) {
        if (lhs.opt.set_idx < 0 || lhs.opt.opt_idx < 0 || pack == nullptr || rhs.str_ptr == nullptr) {
            return false;
        }
        return pack->option_sets[static_cast<size_t>(lhs.opt.set_idx)]
                   .option_keys[static_cast<size_t>(lhs.opt.opt_idx)] == *rhs.str_ptr;
    }
    if (lhs.kind == FastValKind::StringPtr && rhs.kind == FastValKind::IndexedOption) {
        return evalEqualityFast(rhs, lhs, pack);
    }
    if (lhs.kind == FastValKind::IndexedResource && rhs.kind == FastValKind::StringPtr) {
        if (lhs.res_idx < 0 || pack == nullptr || rhs.str_ptr == nullptr) {
            return false;
        }
        return pack->resource_ids[static_cast<size_t>(lhs.res_idx)] == *rhs.str_ptr;
    }
    if (lhs.kind == FastValKind::StringPtr && rhs.kind == FastValKind::IndexedResource) {
        return evalEqualityFast(rhs, lhs, pack);
    }
    if (lhs.kind == FastValKind::Unset || rhs.kind == FastValKind::Unset) {
        return isFastUnset(lhs) && isFastUnset(rhs);
    }
    if (lhs.kind != FastValKind::BoxedPtr && rhs.kind != FastValKind::BoxedPtr) {
        return false;
    }
    return evalEqualityBoxed(fastValToEvalValue(lhs, pack), fastValToEvalValue(rhs, pack));
}

bool evalNodeFast(
    const AstNode& node,
    const EvalEnv& env,
    FastVal& out,
    EvalValue& boxedOut,
    std::string& errOut);

bool evalAccessFast(
    const AstNode& node,
    const EvalEnv& env,
    FastVal& out,
    EvalValue& boxedOut,
    std::string& errOut) {
    const EvalEnv& packEnv = env.packEnv();
    const PackEvalIndex* pack = packEnv.pack_index;

    switch (node.access_kind) {
        case ResolvedAccessKind::LetVar: {
            if (env.lets_fast != nullptr && node.slot_index >= 0 &&
                static_cast<size_t>(node.slot_index) < env.lets_fast_count) {
                return fastValToCheckedOut(
                    env.lets_fast[static_cast<size_t>(node.slot_index)],
                    out, errOut, "non-finite let variable");
            }
            auto it = env.lets.find(node.resolved_key);
            if (it == env.lets.end()) {
                errOut = "unbound let variable '" + node.resolved_key + "'";
                return false;
            }
            return fastValToCheckedOut(
                evalValueToFastView(it->second), out, errOut, "non-finite let variable");
        }
        case ResolvedAccessKind::CraftTime:
            return checkFastNumber(env.craft_time, out, errOut, "non-finite craft_time");
        case ResolvedAccessKind::OptionCandidate: {
            if (env.has_fast_option_value) {
                out = env.fast_option_value;
                return true;
            }
            if (!env.option_value.has_value()) {
                errOut = "'option' is not bound in current evaluation environment";
                return false;
            }
            out = evalValueToFastView(*env.option_value);
            return true;
        }
        case ResolvedAccessKind::GameTicksPerSecond:
            return checkFastNumber(
                packEnv.game_ticks_per_second, out, errOut, "non-finite game.ticks_per_second");
        case ResolvedAccessKind::GameAttr: {
            if (pack != nullptr && node.slot_index >= 0 &&
                static_cast<size_t>(node.slot_index) < pack->game_attrs.size()) {
                return fastValToCheckedOut(
                    pack->game_attrs[static_cast<size_t>(node.slot_index)],
                    out, errOut, "non-finite game attribute");
            }
            auto it = packEnv.game_attrs.find(node.resolved_key);
            if (it != packEnv.game_attrs.end()) {
                return fastValToCheckedOut(
                    evalValueToFastView(it->second), out, errOut, "non-finite game attribute");
            }
            boxedOut = defaultValueForType(node.resolved_type);
            out = evalValueToFastView(boxedOut);
            return true;
        }
        case ResolvedAccessKind::GlobalAccess: {
            if (env.globals_fast != nullptr && node.slot_index >= 0 &&
                static_cast<size_t>(node.slot_index) < env.globals_fast_count) {
                return fastValToCheckedOut(
                    env.globals_fast[static_cast<size_t>(node.slot_index)],
                    out, errOut, "non-finite global value");
            }
            const auto& globalsMap = (env.globals_ptr != nullptr) ? *env.globals_ptr : env.globals;
            auto it = globalsMap.find(node.resolved_key);
            if (it == globalsMap.end()) {
                errOut = "unbound global 'global." + node.resolved_key + "'";
                return false;
            }
            return fastValToCheckedOut(
                evalValueToFastView(it->second), out, errOut, "non-finite global value");
        }
        case ResolvedAccessKind::MachineId:
            out = FastVal::stringPtr(
                env.machine_id_ptr != nullptr ? env.machine_id_ptr : &env.machine.id);
            return true;
        case ResolvedAccessKind::MachineSpeed:
            return checkFastNumber(env.machine.speed, out, errOut, "non-finite machine.speed");
        case ResolvedAccessKind::MachineAttr: {
            if (env.machine_fast_attrs != nullptr && node.slot_index >= 0 &&
                static_cast<size_t>(node.slot_index) < env.machine_fast_attrs_count) {
                return fastValToCheckedOut(
                    env.machine_fast_attrs[static_cast<size_t>(node.slot_index)],
                    out, errOut, "non-finite machine attribute");
            }
            const auto& machineAttrs =
                (env.machine.attrs_ptr != nullptr) ? *env.machine.attrs_ptr : env.machine.attrs;
            const EvalValue* vp = lookupAttrPtrWithDefault(
                machineAttrs, packEnv.machine_attr_defaults, node.resolved_key);
            if (vp != nullptr) {
                return fastValToCheckedOut(
                    evalValueToFastView(*vp), out, errOut, "non-finite machine attribute");
            }
            boxedOut = defaultValueForType(node.resolved_type);
            out = evalValueToFastView(boxedOut);
            return true;
        }
        case ResolvedAccessKind::RecipeId:
            out = FastVal::stringPtr(
                env.recipe_id_ptr != nullptr ? env.recipe_id_ptr : &env.recipe.id);
            return true;
        case ResolvedAccessKind::RecipeTime:
            return checkFastNumber(env.recipe.time, out, errOut, "non-finite recipe.time");
        case ResolvedAccessKind::RecipeTimeRaw:
            return checkFastNumber(env.recipe.time_raw, out, errOut, "non-finite recipe.time_raw");
        case ResolvedAccessKind::RecipeInputItemsTotal:
            return checkFastNumber(
                env.recipe.input_items_total, out, errOut, "non-finite recipe.input_items_total");
        case ResolvedAccessKind::RecipeInputFluidsTotal:
            return checkFastNumber(
                env.recipe.input_fluids_total, out, errOut, "non-finite recipe.input_fluids_total");
        case ResolvedAccessKind::RecipeOutputItemsTotal:
            return checkFastNumber(
                env.recipe.output_items_total, out, errOut, "non-finite recipe.output_items_total");
        case ResolvedAccessKind::RecipeOutputFluidsTotal:
            return checkFastNumber(
                env.recipe.output_fluids_total, out, errOut, "non-finite recipe.output_fluids_total");
        case ResolvedAccessKind::RecipeAttr: {
            if (pack != nullptr && node.slot_index >= 0 && env.recipe_id_ptr != nullptr) {
                const FastVal fv = lookupSparseFastAttr(
                    env.recipe_fast_attrs, env.recipe_fast_attrs_count,
                    pack->recipe_attr_defaults, node.slot_index);
                return fastValToCheckedOut(fv, out, errOut, "non-finite recipe attribute");
            }
            const auto& recipeAttrs =
                (env.recipe.attrs_ptr != nullptr) ? *env.recipe.attrs_ptr : env.recipe.attrs;
            const EvalValue* vp = lookupAttrPtrWithDefault(
                recipeAttrs, packEnv.recipe_attr_defaults, node.resolved_key);
            if (vp != nullptr) {
                return fastValToCheckedOut(
                    evalValueToFastView(*vp), out, errOut, "non-finite recipe attribute");
            }
            boxedOut = defaultValueForType(node.resolved_type);
            out = evalValueToFastView(boxedOut);
            return true;
        }
        case ResolvedAccessKind::ParamAccess: {
            if (env.params_fast != nullptr && node.slot_index >= 0 &&
                static_cast<size_t>(node.slot_index) < env.params_fast_count) {
                const size_t idx = static_cast<size_t>(node.slot_index);
                if (env.params_fast_gen == nullptr || env.params_fast_gen[idx] == env.params_fast_cur_gen) {
                    return fastValToCheckedOut(
                        env.params_fast[idx], out, errOut, "non-finite parameter value");
                }
                if (env.cross_profile_safe_params) {
                    boxedOut = defaultValueForType(node.resolved_type);
                    if (node.resolved_type.kind != ValueKind::Option &&
                        node.resolved_type.kind != ValueKind::Resource &&
                        node.resolved_type.kind != ValueKind::Slots) {
                        out = FastVal::unset();
                    } else {
                        out = FastVal::boxedPtr(&boxedOut);
                    }
                    return true;
                }
                errOut = "unbound parameter 'param." + node.resolved_key + "'";
                return false;
            }
            auto it = env.params.find(node.resolved_key);
            if (it == env.params.end()) {
                if (env.cross_profile_safe_params) {
                    switch (node.resolved_type.kind) {
                        case ValueKind::Option:
                            boxedOut = EvalValue::option(node.resolved_type.option_set, std::nullopt);
                            out = FastVal::boxedPtr(&boxedOut);
                            return true;
                        case ValueKind::Resource:
                            boxedOut = EvalValue::resource(std::nullopt);
                            out = FastVal::boxedPtr(&boxedOut);
                            return true;
                        case ValueKind::Slots:
                            boxedOut = EvalValue::slots(node.resolved_type.option_set, {});
                            out = FastVal::boxedPtr(&boxedOut);
                            return true;
                        default:
                            out = FastVal::unset();
                            return true;
                    }
                }
                errOut = "unbound parameter 'param." + node.resolved_key + "'";
                return false;
            }
            return fastValToCheckedOut(
                evalValueToFastView(it->second), out, errOut, "non-finite parameter value");
        }
        case ResolvedAccessKind::PortDir:
            out = FastVal::stringPtr(env.port_dir_ptr != nullptr ? env.port_dir_ptr : &env.port.dir);
            return true;
        case ResolvedAccessKind::PortAmount:
            return checkFastNumber(env.port.amount, out, errOut, "non-finite port.amount");
        case ResolvedAccessKind::PortChance:
            return checkFastNumber(env.port.chance, out, errOut, "non-finite port.chance");
        case ResolvedAccessKind::PortCatalyst:
            return checkFastNumber(env.port.catalyst, out, errOut, "non-finite port.catalyst");
        case ResolvedAccessKind::PortIndex:
            return checkFastNumber(env.port.index, out, errOut, "non-finite port.index");
        case ResolvedAccessKind::PortBaseResource:
            if (env.port_base_res_idx != -2) {
                out = FastVal::indexedResource(env.port_base_res_idx);
                return true;
            }
            boxedOut = EvalValue::resource(env.port.base_resource);
            out = FastVal::boxedPtr(&boxedOut);
            return true;
        case ResolvedAccessKind::PortResource:
            if (env.port_res_idx != -2) {
                out = FastVal::indexedResource(env.port_res_idx);
                return true;
            }
            boxedOut = EvalValue::resource(env.port.resource);
            out = FastVal::boxedPtr(&boxedOut);
            return true;
        case ResolvedAccessKind::PortAttr: {
            if (pack != nullptr && node.slot_index >= 0 && env.port_dir_ptr != nullptr) {
                const FastVal fv = lookupSparseFastAttr(
                    env.port_fast_attrs, env.port_fast_attrs_count,
                    pack->port_attr_defaults, node.slot_index);
                return fastValToCheckedOut(fv, out, errOut, "non-finite port attribute");
            }
            const auto& portAttrs =
                (env.port.attrs_ptr != nullptr) ? *env.port.attrs_ptr : env.port.attrs;
            const EvalValue* vp = lookupAttrPtrWithDefault(
                portAttrs, packEnv.port_attr_defaults, node.resolved_key);
            if (vp != nullptr) {
                return fastValToCheckedOut(
                    evalValueToFastView(*vp), out, errOut, "non-finite port attribute");
            }
            boxedOut = defaultValueForType(node.resolved_type);
            out = evalValueToFastView(boxedOut);
            return true;
        }
        case ResolvedAccessKind::NodeMachines:
            return checkFastNumber(env.node.machines, out, errOut, "non-finite node.machines");
        case ResolvedAccessKind::NodeCrafts:
            return checkFastNumber(env.node.crafts, out, errOut, "non-finite node.crafts");

        // Value-level postfix member accesses:
        case ResolvedAccessKind::OptionKey: {
            FastVal lhs;
            if (!evalNodeFast(*node.left, env, lhs, boxedOut, errOut)) {
                return false;
            }
            if (lhs.kind == FastValKind::IndexedOption && pack != nullptr) {
                if (lhs.opt.set_idx < 0 || lhs.opt.opt_idx < 0) {
                    errOut = "cannot access '.key' on unset (null) option";
                    return false;
                }
                out = FastVal::stringPtr(
                    &pack->option_sets[static_cast<size_t>(lhs.opt.set_idx)]
                         .option_keys[static_cast<size_t>(lhs.opt.opt_idx)]);
                return true;
            }
            const OptionValue& opt = lhs.eval_ptr->asOption();
            if (!opt.key.has_value()) {
                errOut = "cannot access '.key' on unset (null) option";
                return false;
            }
            out = FastVal::stringPtr(&(*opt.key));
            return true;
        }
        case ResolvedAccessKind::OptionAttr: {
            FastVal lhs;
            if (!evalNodeFast(*node.left, env, lhs, boxedOut, errOut)) {
                return false;
            }
            if (lhs.kind == FastValKind::IndexedOption && pack != nullptr) {
                if (lhs.opt.set_idx < 0 || lhs.opt.opt_idx < 0) {
                    errOut = "cannot access '." + node.resolved_key + "' on unset (null) option";
                    return false;
                }
                if (node.slot_index == lhs.opt.set_idx && node.sub_index >= 0) {
                    const auto& os = pack->option_sets[static_cast<size_t>(lhs.opt.set_idx)];
                    const FastVal fv = os.flat_attrs[
                        static_cast<size_t>(lhs.opt.opt_idx) * os.num_attrs +
                        static_cast<size_t>(node.sub_index)];
                    return fastValToCheckedOut(fv, out, errOut, "non-finite option attribute");
                }
                const auto& os = pack->option_sets[static_cast<size_t>(lhs.opt.set_idx)];
                const EvalValue* vp = lookupOptionAttrPtr(
                    env, os.id, os.option_keys[static_cast<size_t>(lhs.opt.opt_idx)], node.resolved_key);
                if (vp != nullptr) {
                    return fastValToCheckedOut(
                        evalValueToFastView(*vp), out, errOut, "non-finite option attribute");
                }
                boxedOut = defaultValueForType(node.resolved_type);
                out = evalValueToFastView(boxedOut);
                return true;
            }
            const OptionValue& opt = lhs.eval_ptr->asOption();
            if (!opt.key.has_value()) {
                errOut = "cannot access '." + node.resolved_key + "' on unset (null) option";
                return false;
            }
            const EvalValue* vp = lookupOptionAttrPtr(
                env, opt.option_set, *opt.key, node.resolved_key);
            if (vp != nullptr) {
                return fastValToCheckedOut(
                    evalValueToFastView(*vp), out, errOut, "non-finite option attribute");
            }
            boxedOut = defaultValueForType(node.resolved_type);
            out = evalValueToFastView(boxedOut);
            return true;
        }
        case ResolvedAccessKind::ResourceId: {
            FastVal lhs;
            if (!evalNodeFast(*node.left, env, lhs, boxedOut, errOut)) {
                return false;
            }
            if (lhs.kind == FastValKind::IndexedResource && pack != nullptr) {
                if (lhs.res_idx < 0) {
                    errOut = "cannot access '.id' on unset (null) resource";
                    return false;
                }
                out = FastVal::stringPtr(&pack->resource_ids[static_cast<size_t>(lhs.res_idx)]);
                return true;
            }
            const ResourceValue& rv = lhs.eval_ptr->asResource();
            if (!rv.id.has_value()) {
                errOut = "cannot access '.id' on unset (null) resource";
                return false;
            }
            out = FastVal::stringPtr(&(*rv.id));
            return true;
        }
        case ResolvedAccessKind::ResourceAttr: {
            FastVal lhs;
            if (!evalNodeFast(*node.left, env, lhs, boxedOut, errOut)) {
                return false;
            }
            if (lhs.kind == FastValKind::IndexedResource && pack != nullptr) {
                if (lhs.res_idx < 0) {
                    errOut = "cannot access '." + node.resolved_key + "' on unset (null) resource";
                    return false;
                }
                if (node.slot_index >= 0 &&
                    static_cast<size_t>(lhs.res_idx) < pack->resource_fast_attrs.size()) {
                    const auto& rattrs = pack->resource_fast_attrs[static_cast<size_t>(lhs.res_idx)];
                    const FastVal fv = lookupSparseFastAttr(
                        rattrs.data(), rattrs.size(), pack->resource_attr_defaults, node.slot_index);
                    return fastValToCheckedOut(fv, out, errOut, "non-finite resource attribute");
                }
                const std::string& rid = pack->resource_ids[static_cast<size_t>(lhs.res_idx)];
                auto res_it = packEnv.resources.find(rid);
                static const std::unordered_map<std::string, EvalValue> kEmptyAttrs;
                const auto& rattrs = (res_it != packEnv.resources.end()) ? res_it->second.attrs : kEmptyAttrs;
                const EvalValue* vp = lookupAttrPtrWithDefault(
                    rattrs, packEnv.resource_attr_defaults, node.resolved_key);
                if (vp != nullptr) {
                    return fastValToCheckedOut(
                        evalValueToFastView(*vp), out, errOut, "non-finite resource attribute");
                }
                boxedOut = defaultValueForType(node.resolved_type);
                out = evalValueToFastView(boxedOut);
                return true;
            }
            const ResourceValue& rv = lhs.eval_ptr->asResource();
            if (!rv.id.has_value()) {
                errOut = "cannot access '." + node.resolved_key + "' on unset (null) resource";
                return false;
            }
            auto res_it = packEnv.resources.find(*rv.id);
            static const std::unordered_map<std::string, EvalValue> kEmptyAttrs;
            const auto& rattrs = (res_it != packEnv.resources.end()) ? res_it->second.attrs : kEmptyAttrs;
            const EvalValue* vp = lookupAttrPtrWithDefault(
                rattrs, packEnv.resource_attr_defaults, node.resolved_key);
            if (vp != nullptr) {
                return fastValToCheckedOut(
                    evalValueToFastView(*vp), out, errOut, "non-finite resource attribute");
            }
            boxedOut = defaultValueForType(node.resolved_type);
            out = evalValueToFastView(boxedOut);
            return true;
        }
        case ResolvedAccessKind::SlotsAttr: {
            FastVal lhs;
            if (!evalNodeFast(*node.left, env, lhs, boxedOut, errOut)) {
                return false;
            }
            const SlotsValue& sv = lhs.eval_ptr->asSlots();
            std::vector<double> values;
            values.reserve(sv.active_slots.size());
            for (const auto& slot_key : sv.active_slots) {
                if (!slot_key.has_value()) {
                    continue;
                }
                const EvalValue* vp = lookupOptionAttrPtr(
                    env, sv.option_set, *slot_key, node.resolved_key);
                double num = (vp != nullptr && vp->isNumber()) ? vp->asNumber() : 0.0;
                if (!std::isfinite(num)) {
                    errOut = "non-finite slot attribute '" + node.resolved_key + "'";
                    return false;
                }
                values.push_back(normalizeZero(num));
            }
            boxedOut = EvalValue::numberList(std::move(values));
            out = FastVal::boxedPtr(&boxedOut);
            return true;
        }
        case ResolvedAccessKind::None:
            break;
    }
    errOut = "unresolved identifier or member access";
    return false;
}

bool evalCallFast(
    const AstNode& node,
    const EvalEnv& env,
    FastVal& out,
    EvalValue& boxedOut,
    std::string& errOut) {
    const EvalEnv& packEnv = env.packEnv();
    const PackEvalIndex* pack = packEnv.pack_index;

    switch (node.builtin_func) {
        case BuiltinFunc::If: {
            FastVal cond_v;
            if (!evalNodeFast(*node.args[0], env, cond_v, boxedOut, errOut)) {
                return false;
            }
            const bool cond = !isFastUnset(cond_v) && asFastBool(cond_v);
            return evalNodeFast(*(cond ? node.args[1] : node.args[2]), env, out, boxedOut, errOut);
        }
        case BuiltinFunc::MinScalar:
        case BuiltinFunc::MaxScalar: {
            const bool is_min = (node.builtin_func == BuiltinFunc::MinScalar);
            FastVal first;
            if (!evalNodeFast(*node.args[0], env, first, boxedOut, errOut)) {
                return false;
            }
            if (isFastUnset(first)) {
                errOut = "cannot evaluate min/max on unset (null) parameter";
                return false;
            }
            double best = first.d;
            for (size_t i = 1; i < node.args.size(); ++i) {
                FastVal cur;
                if (!evalNodeFast(*node.args[i], env, cur, boxedOut, errOut)) {
                    return false;
                }
                if (isFastUnset(cur)) {
                    errOut = "cannot evaluate min/max on unset (null) parameter";
                    return false;
                }
                if (is_min ? (cur.d < best) : (cur.d > best)) {
                    best = cur.d;
                }
            }
            return checkFastNumber(best, out, errOut);
        }
        case BuiltinFunc::MinList:
        case BuiltinFunc::MaxList: {
            const bool is_min = (node.builtin_func == BuiltinFunc::MinList);
            FastVal list_v;
            if (!evalNodeFast(*node.args[0], env, list_v, boxedOut, errOut)) {
                return false;
            }
            EvalValue savedList;
            const std::vector<double>* valsPtr = &list_v.eval_ptr->asNumberList().values;
            if (list_v.eval_ptr == &boxedOut && node.args.size() == 2) {
                savedList = std::move(boxedOut);
                valsPtr = &savedList.asNumberList().values;
            }
            double def_val = 0.0;
            if (node.args.size() == 2) {
                FastVal def_v;
                if (!evalNodeFast(*node.args[1], env, def_v, boxedOut, errOut)) {
                    return false;
                }
                if (isFastUnset(def_v)) {
                    errOut = "cannot evaluate min/max default on unset (null) parameter";
                    return false;
                }
                def_val = def_v.d;
            }
            if (valsPtr->empty()) {
                return checkFastNumber(def_val, out, errOut);
            }
            double best = (*valsPtr)[0];
            for (size_t i = 1; i < valsPtr->size(); ++i) {
                if (is_min ? ((*valsPtr)[i] < best) : ((*valsPtr)[i] > best)) {
                    best = (*valsPtr)[i];
                }
            }
            return checkFastNumber(best, out, errOut);
        }
        case BuiltinFunc::Clamp: {
            FastVal x_v, lo_v, hi_v;
            if (!evalNodeFast(*node.args[0], env, x_v, boxedOut, errOut)) return false;
            if (!evalNodeFast(*node.args[1], env, lo_v, boxedOut, errOut)) return false;
            if (!evalNodeFast(*node.args[2], env, hi_v, boxedOut, errOut)) return false;
            if (isFastUnset(x_v) || isFastUnset(lo_v) || isFastUnset(hi_v)) {
                errOut = "cannot evaluate clamp() on unset (null) parameter";
                return false;
            }
            if (lo_v.d > hi_v.d) {
                errOut = "clamp(" + formatNumberForError(x_v.d) + ", " +
                         formatNumberForError(lo_v.d) + ", " +
                         formatNumberForError(hi_v.d) + "): lower bound exceeds upper bound";
                return false;
            }
            return checkFastNumber(std::clamp(x_v.d, lo_v.d, hi_v.d), out, errOut);
        }
        case BuiltinFunc::Floor: {
            FastVal r;
            if (!evalNodeFast(*node.args[0], env, r, boxedOut, errOut)) return false;
            if (isFastUnset(r)) { errOut = "cannot evaluate floor() on unset (null) parameter"; return false; }
            return checkFastNumber(std::floor(r.d), out, errOut);
        }
        case BuiltinFunc::Ceil: {
            FastVal r;
            if (!evalNodeFast(*node.args[0], env, r, boxedOut, errOut)) return false;
            if (isFastUnset(r)) { errOut = "cannot evaluate ceil() on unset (null) parameter"; return false; }
            return checkFastNumber(std::ceil(r.d), out, errOut);
        }
        case BuiltinFunc::Round: {
            FastVal r;
            if (!evalNodeFast(*node.args[0], env, r, boxedOut, errOut)) return false;
            if (isFastUnset(r)) { errOut = "cannot evaluate round() on unset (null) parameter"; return false; }
            return checkFastNumber(std::round(r.d), out, errOut);
        }
        case BuiltinFunc::Abs: {
            FastVal r;
            if (!evalNodeFast(*node.args[0], env, r, boxedOut, errOut)) return false;
            if (isFastUnset(r)) { errOut = "cannot evaluate abs() on unset (null) parameter"; return false; }
            return checkFastNumber(std::abs(r.d), out, errOut);
        }
        case BuiltinFunc::Sqrt: {
            FastVal r;
            if (!evalNodeFast(*node.args[0], env, r, boxedOut, errOut)) return false;
            if (isFastUnset(r)) { errOut = "cannot evaluate sqrt() on unset (null) parameter"; return false; }
            if (r.d < 0.0) {
                errOut = "sqrt(" + formatNumberForError(r.d) + "): argument must be >= 0";
                return false;
            }
            return checkFastNumber(std::sqrt(r.d), out, errOut, "sqrt() produced non-finite result");
        }
        case BuiltinFunc::Pow: {
            FastVal a_v, b_v;
            if (!evalNodeFast(*node.args[0], env, a_v, boxedOut, errOut)) return false;
            if (!evalNodeFast(*node.args[1], env, b_v, boxedOut, errOut)) return false;
            if (isFastUnset(a_v) || isFastUnset(b_v)) {
                errOut = "cannot evaluate pow() on unset (null) parameter";
                return false;
            }
            return checkFastNumber(std::pow(a_v.d, b_v.d), out, errOut, "pow() produced non-finite result");
        }
        case BuiltinFunc::Exp: {
            FastVal r;
            if (!evalNodeFast(*node.args[0], env, r, boxedOut, errOut)) return false;
            if (isFastUnset(r)) { errOut = "cannot evaluate exp() on unset (null) parameter"; return false; }
            return checkFastNumber(std::exp(r.d), out, errOut, "exp() produced non-finite result");
        }
        case BuiltinFunc::Ln: {
            FastVal r;
            if (!evalNodeFast(*node.args[0], env, r, boxedOut, errOut)) return false;
            if (isFastUnset(r)) { errOut = "cannot evaluate ln() on unset (null) parameter"; return false; }
            if (r.d <= 0.0) {
                errOut = "ln(" + formatNumberForError(r.d) + "): argument must be > 0";
                return false;
            }
            return checkFastNumber(std::log(r.d), out, errOut, "ln() produced non-finite result");
        }
        case BuiltinFunc::Log: {
            FastVal x_v, base_v;
            if (!evalNodeFast(*node.args[0], env, x_v, boxedOut, errOut)) return false;
            if (!evalNodeFast(*node.args[1], env, base_v, boxedOut, errOut)) return false;
            if (isFastUnset(x_v) || isFastUnset(base_v)) {
                errOut = "cannot evaluate log() on unset (null) parameter";
                return false;
            }
            const double x = x_v.d;
            const double base = base_v.d;
            if (x <= 0.0) {
                errOut = "log(" + formatNumberForError(x) + ", " +
                         formatNumberForError(base) + "): argument must be > 0";
                return false;
            }
            if (base <= 0.0 || base == 1.0) {
                errOut = "log(" + formatNumberForError(x) + ", " +
                         formatNumberForError(base) + "): base must be > 0 and != 1";
                return false;
            }
            return checkFastNumber(std::log(x) / std::log(base), out, errOut,
                                   "log() produced non-finite result");
        }
        case BuiltinFunc::LookupArray: {
            FastVal key_v;
            if (!evalNodeFast(*node.args[1], env, key_v, boxedOut, errOut)) return false;
            if (isFastUnset(key_v)) {
                errOut = "lookup(\"" + node.resolved_key + "\", ...): index parameter is unset (null)";
                return false;
            }
            const double key = key_v.d;
            if (!std::isfinite(key) || std::abs(key - std::round(key)) > 1e-9) {
                errOut = "lookup(\"" + node.resolved_key + "\", " +
                         formatNumberForError(key) + "): index must be an integer";
                return false;
            }
            const long long idx = std::llround(key);
            if (pack != nullptr && node.slot_index >= 0 &&
                static_cast<size_t>(node.slot_index) < pack->array_tables.size()) {
                const auto& tbl = pack->array_tables[static_cast<size_t>(node.slot_index)];
                if (idx >= 0 && static_cast<size_t>(idx) < tbl.size()) {
                    return checkFastNumber(tbl[static_cast<size_t>(idx)], out, errOut,
                                           "lookup() returned non-finite table value");
                }
            } else {
                auto tbl_it = packEnv.array_tables.find(node.resolved_key);
                if (tbl_it != packEnv.array_tables.end() &&
                    idx >= 0 && static_cast<size_t>(idx) < tbl_it->second.size()) {
                    return checkFastNumber(tbl_it->second[static_cast<size_t>(idx)], out, errOut,
                                           "lookup() returned non-finite table value");
                }
            }
            if (node.args.size() == 3) {
                return evalNodeFast(*node.args[2], env, out, boxedOut, errOut);
            }
            errOut = "lookup(\"" + node.resolved_key + "\", " +
                     std::to_string(idx) + "): index out of bounds";
            return false;
        }
        case BuiltinFunc::LookupObject: {
            FastVal key_v;
            if (!evalNodeFast(*node.args[1], env, key_v, boxedOut, errOut)) return false;
            if (isFastUnset(key_v)) {
                errOut = "lookup(\"" + node.resolved_key + "\", ...): key parameter is unset (null)";
                return false;
            }
            const std::string* keyPtr = nullptr;
            if (key_v.kind == FastValKind::StringPtr) {
                keyPtr = key_v.str_ptr;
            } else if (key_v.kind == FastValKind::IndexedOption && pack != nullptr) {
                if (key_v.opt.set_idx < 0 || key_v.opt.opt_idx < 0) {
                    errOut = "lookup(\"" + node.resolved_key + "\", ...): option argument is unset (null)";
                    return false;
                }
                keyPtr = &pack->option_sets[static_cast<size_t>(key_v.opt.set_idx)]
                              .option_keys[static_cast<size_t>(key_v.opt.opt_idx)];
            } else if (key_v.kind == FastValKind::IndexedResource && pack != nullptr) {
                if (key_v.res_idx < 0) {
                    errOut = "lookup(\"" + node.resolved_key + "\", ...): resource argument is unset (null)";
                    return false;
                }
                keyPtr = &pack->resource_ids[static_cast<size_t>(key_v.res_idx)];
            } else if (key_v.kind == FastValKind::BoxedPtr && key_v.eval_ptr != nullptr) {
                if (key_v.eval_ptr->isString()) {
                    keyPtr = &key_v.eval_ptr->asString();
                } else if (key_v.eval_ptr->isOption()) {
                    const auto& opt = key_v.eval_ptr->asOption();
                    if (!opt.key.has_value()) {
                        errOut = "lookup(\"" + node.resolved_key + "\", ...): option argument is unset (null)";
                        return false;
                    }
                    keyPtr = &(*opt.key);
                } else if (key_v.eval_ptr->isResource()) {
                    const auto& rv = key_v.eval_ptr->asResource();
                    if (!rv.id.has_value()) {
                        errOut = "lookup(\"" + node.resolved_key + "\", ...): resource argument is unset (null)";
                        return false;
                    }
                    keyPtr = &(*rv.id);
                }
            }

            static const std::string kEmptyStr;
            const std::string& key_str = (keyPtr != nullptr) ? *keyPtr : kEmptyStr;
            if (pack != nullptr && node.slot_index >= 0 &&
                static_cast<size_t>(node.slot_index) < pack->object_tables.size()) {
                const auto& tbl = pack->object_tables[static_cast<size_t>(node.slot_index)];
                auto val_it = tbl.find(key_str);
                if (val_it != tbl.end()) {
                    return checkFastNumber(val_it->second, out, errOut,
                                           "lookup() returned non-finite table value");
                }
            } else {
                auto tbl_it = packEnv.object_tables.find(node.resolved_key);
                if (tbl_it != packEnv.object_tables.end()) {
                    auto val_it = tbl_it->second.find(key_str);
                    if (val_it != tbl_it->second.end()) {
                        return checkFastNumber(val_it->second, out, errOut,
                                               "lookup() returned non-finite table value");
                    }
                }
            }
            if (node.args.size() == 3) {
                return evalNodeFast(*node.args[2], env, out, boxedOut, errOut);
            }
            errOut = "lookup(\"" + node.resolved_key + "\", \"" + key_str + "\"): key not found";
            return false;
        }
        case BuiltinFunc::HasTag: {
            FastVal res_arg;
            if (!evalNodeFast(*node.args[0], env, res_arg, boxedOut, errOut)) return false;
            EvalValue savedRes;
            if (res_arg.kind == FastValKind::BoxedPtr && res_arg.eval_ptr == &boxedOut) {
                savedRes = std::move(boxedOut);
                res_arg = FastVal::boxedPtr(&savedRes);
            }
            FastVal tag_arg;
            if (!evalNodeFast(*node.args[1], env, tag_arg, boxedOut, errOut)) return false;
            if (isFastUnset(res_arg) || isFastUnset(tag_arg)) {
                errOut = "has_tag(): argument is unset (null)";
                return false;
            }
            const std::string* tagStr = tryGetFastStringPtr(tag_arg);
            if (tagStr == nullptr) {
                errOut = "has_tag(): argument is unset (null)";
                return false;
            }
            if (res_arg.kind == FastValKind::IndexedResource && pack != nullptr) {
                if (res_arg.res_idx < 0) {
                    errOut = "has_tag(): resource argument is unset (null)";
                    return false;
                }
                const bool found =
                    static_cast<size_t>(res_arg.res_idx) < pack->resource_tags.size() &&
                    pack->resource_tags[static_cast<size_t>(res_arg.res_idx)].find(*tagStr) !=
                        pack->resource_tags[static_cast<size_t>(res_arg.res_idx)].end();
                out = FastVal::boolean(found);
                return true;
            }
            const auto& rv = res_arg.eval_ptr->asResource();
            if (!rv.id.has_value()) {
                errOut = "has_tag(): resource argument is unset (null)";
                return false;
            }
            auto res_it = packEnv.resources.find(*rv.id);
            const bool found = (res_it != packEnv.resources.end()) &&
                               (res_it->second.tags.find(*tagStr) != res_it->second.tags.end());
            out = FastVal::boolean(found);
            return true;
        }
        case BuiltinFunc::Sum: {
            FastVal list_v;
            if (!evalNodeFast(*node.args[0], env, list_v, boxedOut, errOut)) return false;
            double sum = 0.0;
            for (double v : list_v.eval_ptr->asNumberList().values) {
                sum += v;
            }
            return checkFastNumber(sum, out, errOut, "sum() produced non-finite result");
        }
        case BuiltinFunc::CountAll: {
            FastVal slots_v;
            if (!evalNodeFast(*node.args[0], env, slots_v, boxedOut, errOut)) return false;
            size_t count = 0;
            for (const auto& s : slots_v.eval_ptr->asSlots().active_slots) {
                if (s.has_value()) {
                    ++count;
                }
            }
            out = FastVal::number(static_cast<double>(count));
            return true;
        }
        case BuiltinFunc::CountKey: {
            FastVal slots_v;
            if (!evalNodeFast(*node.args[0], env, slots_v, boxedOut, errOut)) return false;
            const std::string& target_key = node.args[1]->string_value;
            size_t count = 0;
            for (const auto& s : slots_v.eval_ptr->asSlots().active_slots) {
                if (s.has_value() && *s == target_key) {
                    ++count;
                }
            }
            out = FastVal::number(static_cast<double>(count));
            return true;
        }
        case BuiltinFunc::IsSetParam:
        case BuiltinFunc::IsSetGlobal: {
            FastVal arg_v;
            if (!evalNodeFast(*node.args[0], env, arg_v, boxedOut, errOut)) return false;
            if (isFastUnset(arg_v)) {
                out = FastVal::boolean(false);
                return true;
            }
            if (arg_v.kind == FastValKind::IndexedOption) {
                out = FastVal::boolean(arg_v.opt.set_idx >= 0 && arg_v.opt.opt_idx >= 0);
                return true;
            }
            if (arg_v.kind == FastValKind::IndexedResource) {
                out = FastVal::boolean(arg_v.res_idx >= 0);
                return true;
            }
            if (arg_v.kind == FastValKind::BoxedPtr && arg_v.eval_ptr != nullptr) {
                if (arg_v.eval_ptr->isOption()) {
                    out = FastVal::boolean(arg_v.eval_ptr->asOption().key.has_value());
                    return true;
                }
                if (arg_v.eval_ptr->isResource()) {
                    out = FastVal::boolean(arg_v.eval_ptr->asResource().id.has_value());
                    return true;
                }
                if (arg_v.eval_ptr->isSlots()) {
                    const auto& slots = arg_v.eval_ptr->asSlots().active_slots;
                    const bool any_non_empty = std::any_of(
                        slots.begin(), slots.end(),
                        [](const std::optional<std::string>& s) { return s.has_value(); });
                    out = FastVal::boolean(any_non_empty);
                    return true;
                }
            }
            out = FastVal::boolean(true);
            return true;
        }
    }
    errOut = "unknown built-in function";
    return false;
}

bool evalNodeFast(
    const AstNode& node,
    const EvalEnv& env,
    FastVal& out,
    EvalValue& boxedOut,
    std::string& errOut) {
    switch (node.kind) {
        case AstKind::NumberLit:
            return checkFastNumber(node.number_value, out, errOut);
        case AstKind::BoolLit:
            out = FastVal::boolean(node.bool_value);
            return true;
        case AstKind::StringLit:
            out = FastVal::stringPtr(&node.string_value);
            return true;
        case AstKind::Ident:
        case AstKind::Member:
            return evalAccessFast(node, env, out, boxedOut, errOut);
        case AstKind::UnaryOp: {
            FastVal op_v;
            if (!evalNodeFast(*node.left, env, op_v, boxedOut, errOut)) return false;
            if (node.unary_op == UnaryOpKind::Negate) {
                if (isFastUnset(op_v)) {
                    errOut = "cannot negate unset (null) parameter";
                    return false;
                }
                return checkFastNumber(-op_v.d, out, errOut);
            }
            out = FastVal::boolean(!(!isFastUnset(op_v) && asFastBool(op_v)));
            return true;
        }
        case AstKind::BinaryOp: {
            // Short-circuiting logical operators (§5.2)
            if (node.binary_op == BinaryOpKind::Or) {
                FastVal lv;
                if (!evalNodeFast(*node.left, env, lv, boxedOut, errOut)) return false;
                if (!isFastUnset(lv) && asFastBool(lv)) {
                    out = FastVal::boolean(true);
                    return true;
                }
                FastVal rv;
                if (!evalNodeFast(*node.right, env, rv, boxedOut, errOut)) return false;
                out = FastVal::boolean(!isFastUnset(rv) && asFastBool(rv));
                return true;
            }
            if (node.binary_op == BinaryOpKind::And) {
                FastVal lv;
                if (!evalNodeFast(*node.left, env, lv, boxedOut, errOut)) return false;
                if (isFastUnset(lv) || !asFastBool(lv)) {
                    out = FastVal::boolean(false);
                    return true;
                }
                FastVal rv;
                if (!evalNodeFast(*node.right, env, rv, boxedOut, errOut)) return false;
                out = FastVal::boolean(!isFastUnset(rv) && asFastBool(rv));
                return true;
            }

            FastVal lv;
            if (!evalNodeFast(*node.left, env, lv, boxedOut, errOut)) return false;
            EvalValue savedLhs;
            if (lv.kind == FastValKind::BoxedPtr && lv.eval_ptr == &boxedOut) {
                savedLhs = std::move(boxedOut);
                lv = FastVal::boxedPtr(&savedLhs);
            }
            FastVal rv;
            if (!evalNodeFast(*node.right, env, rv, boxedOut, errOut)) return false;

            switch (node.binary_op) {
                case BinaryOpKind::Eq:
                    out = FastVal::boolean(evalEqualityFast(lv, rv, env.packEnv().pack_index));
                    return true;
                case BinaryOpKind::Ne:
                    out = FastVal::boolean(!evalEqualityFast(lv, rv, env.packEnv().pack_index));
                    return true;
                case BinaryOpKind::Lt:
                    out = FastVal::boolean(!(isFastUnset(lv) || isFastUnset(rv)) && lv.d < rv.d);
                    return true;
                case BinaryOpKind::Le:
                    out = FastVal::boolean(!(isFastUnset(lv) || isFastUnset(rv)) && lv.d <= rv.d);
                    return true;
                case BinaryOpKind::Gt:
                    out = FastVal::boolean(!(isFastUnset(lv) || isFastUnset(rv)) && lv.d > rv.d);
                    return true;
                case BinaryOpKind::Ge:
                    out = FastVal::boolean(!(isFastUnset(lv) || isFastUnset(rv)) && lv.d >= rv.d);
                    return true;
                case BinaryOpKind::Add:
                    if (isFastUnset(lv) || isFastUnset(rv)) {
                        errOut = "cannot add unset (null) parameter";
                        return false;
                    }
                    return checkFastNumber(lv.d + rv.d, out, errOut);
                case BinaryOpKind::Sub:
                    if (isFastUnset(lv) || isFastUnset(rv)) {
                        errOut = "cannot subtract unset (null) parameter";
                        return false;
                    }
                    return checkFastNumber(lv.d - rv.d, out, errOut);
                case BinaryOpKind::Mul:
                    if (isFastUnset(lv) || isFastUnset(rv)) {
                        errOut = "cannot multiply unset (null) parameter";
                        return false;
                    }
                    return checkFastNumber(lv.d * rv.d, out, errOut);
                case BinaryOpKind::Div:
                    if (isFastUnset(lv) || isFastUnset(rv)) {
                        errOut = "cannot divide unset (null) parameter";
                        return false;
                    }
                    if (rv.d == 0.0) {
                        errOut = "division by zero";
                        return false;
                    }
                    return checkFastNumber(lv.d / rv.d, out, errOut, "division produced non-finite result");
                case BinaryOpKind::Mod:
                    if (isFastUnset(lv) || isFastUnset(rv)) {
                        errOut = "cannot compute modulo on unset (null) parameter";
                        return false;
                    }
                    if (rv.d == 0.0) {
                        errOut = "modulo by zero";
                        return false;
                    }
                    return checkFastNumber(
                        std::fmod(lv.d, rv.d), out, errOut, "modulo produced non-finite result");
                case BinaryOpKind::Pow:
                    if (isFastUnset(lv) || isFastUnset(rv)) {
                        errOut = "cannot exponentiate unset (null) parameter";
                        return false;
                    }
                    return checkFastNumber(
                        std::pow(lv.d, rv.d), out, errOut, "exponentiation '^' produced non-finite result");
                default:
                    break;
            }
            break;
        }
        case AstKind::Call:
            return evalCallFast(node, env, out, boxedOut, errOut);
    }
    errOut = "invalid AST node";
    return false;
}

void bindNodeSlots(
    AstNode& node,
    const PackEvalIndex& packIndex,
    const std::unordered_map<std::string, int32_t>* letIndexMap) {
    node.slot_index = -1;
    node.sub_index = -1;

    switch (node.kind) {
        case AstKind::Ident:
        case AstKind::Member: {
            switch (node.access_kind) {
                case ResolvedAccessKind::LetVar:
                    if (letIndexMap != nullptr) {
                        auto it = letIndexMap->find(node.resolved_key);
                        if (it != letIndexMap->end()) node.slot_index = it->second;
                    }
                    break;
                case ResolvedAccessKind::ParamAccess: {
                    auto it = packIndex.param_index.find(node.resolved_key);
                    if (it != packIndex.param_index.end()) node.slot_index = it->second;
                    break;
                }
                case ResolvedAccessKind::GlobalAccess: {
                    auto it = packIndex.global_index.find(node.resolved_key);
                    if (it != packIndex.global_index.end()) node.slot_index = it->second;
                    break;
                }
                case ResolvedAccessKind::GameAttr: {
                    auto it = packIndex.game_attr_index.find(node.resolved_key);
                    if (it != packIndex.game_attr_index.end()) node.slot_index = it->second;
                    break;
                }
                case ResolvedAccessKind::MachineAttr: {
                    auto it = packIndex.machine_attr_index.find(node.resolved_key);
                    if (it != packIndex.machine_attr_index.end()) node.slot_index = it->second;
                    break;
                }
                case ResolvedAccessKind::RecipeAttr: {
                    auto it = packIndex.recipe_attr_index.find(node.resolved_key);
                    if (it != packIndex.recipe_attr_index.end()) node.slot_index = it->second;
                    break;
                }
                case ResolvedAccessKind::PortAttr: {
                    auto it = packIndex.port_attr_index.find(node.resolved_key);
                    if (it != packIndex.port_attr_index.end()) node.slot_index = it->second;
                    break;
                }
                case ResolvedAccessKind::ResourceAttr: {
                    auto it = packIndex.resource_attr_index.find(node.resolved_key);
                    if (it != packIndex.resource_attr_index.end()) node.slot_index = it->second;
                    break;
                }
                case ResolvedAccessKind::OptionAttr: {
                    if (node.left != nullptr && node.left->resolved_type.kind == ValueKind::Option) {
                        auto sit = packIndex.option_set_index.find(node.left->resolved_type.option_set);
                        if (sit != packIndex.option_set_index.end()) {
                            node.slot_index = sit->second;
                            const auto& os = packIndex.option_sets[static_cast<size_t>(sit->second)];
                            auto ait = os.attr_name_to_idx.find(node.resolved_key);
                            if (ait != os.attr_name_to_idx.end()) {
                                node.sub_index = ait->second;
                            }
                        }
                    }
                    break;
                }
                default:
                    break;
            }
            break;
        }
        case AstKind::Call: {
            if (node.builtin_func == BuiltinFunc::LookupArray) {
                auto it = packIndex.array_table_index.find(node.resolved_key);
                if (it != packIndex.array_table_index.end()) node.slot_index = it->second;
            } else if (node.builtin_func == BuiltinFunc::LookupObject) {
                auto it = packIndex.object_table_index.find(node.resolved_key);
                if (it != packIndex.object_table_index.end()) node.slot_index = it->second;
            }
            break;
        }
        default:
            break;
    }

    if (node.left != nullptr) bindNodeSlots(*node.left, packIndex, letIndexMap);
    if (node.right != nullptr) bindNodeSlots(*node.right, packIndex, letIndexMap);
    for (auto& arg : node.args) {
        if (arg != nullptr) bindNodeSlots(*arg, packIndex, letIndexMap);
    }
}

} // namespace

EvalValue fastValToEvalValue(const FastVal& v, const PackEvalIndex* packIndex) {
    switch (v.kind) {
        case FastValKind::Unset:
            return EvalValue::unset();
        case FastValKind::Number:
            return EvalValue::number(v.d);
        case FastValKind::Bool:
            return EvalValue::boolean(v.b);
        case FastValKind::StringPtr:
            return EvalValue::string(v.str_ptr != nullptr ? *v.str_ptr : std::string{});
        case FastValKind::IndexedOption: {
            if (packIndex != nullptr && v.opt.set_idx >= 0 &&
                static_cast<size_t>(v.opt.set_idx) < packIndex->option_sets.size()) {
                const auto& os = packIndex->option_sets[static_cast<size_t>(v.opt.set_idx)];
                if (v.opt.opt_idx >= 0 && static_cast<size_t>(v.opt.opt_idx) < os.option_keys.size()) {
                    return EvalValue::option(os.id, os.option_keys[static_cast<size_t>(v.opt.opt_idx)]);
                }
                return EvalValue::option(os.id, std::nullopt);
            }
            return EvalValue::option({}, std::nullopt);
        }
        case FastValKind::IndexedResource: {
            if (packIndex != nullptr && v.res_idx >= 0 &&
                static_cast<size_t>(v.res_idx) < packIndex->resource_ids.size()) {
                return EvalValue::resource(packIndex->resource_ids[static_cast<size_t>(v.res_idx)]);
            }
            return EvalValue::resource(std::nullopt);
        }
        case FastValKind::BoxedPtr:
            return (v.eval_ptr != nullptr) ? *v.eval_ptr : EvalValue::unset();
    }
    return EvalValue::unset();
}

bool evaluateFast(
    const CompiledExpr& expr,
    const EvalEnv& env,
    FastVal& outVal,
    EvalValue& boxedOut,
    std::string& errOut) {
    if (!expr.isValid()) {
        errOut = "cannot evaluate invalid compiled expression";
        return false;
    }
    return evalNodeFast(*expr.root, env, outVal, boxedOut, errOut);
}

EvalResult evaluate(const CompiledExpr& expr, const EvalEnv& env) {
    if (!expr.isValid()) {
        return EvalResult::failure("cannot evaluate invalid compiled expression");
    }
    FastVal outVal;
    EvalValue boxedOut;
    std::string errOut;
    if (!evalNodeFast(*expr.root, env, outVal, boxedOut, errOut)) {
        return EvalResult::failure(std::move(errOut));
    }
    return EvalResult::success(fastValToEvalValue(outVal, env.packEnv().pack_index));
}

void bindAstSlots(
    CompiledExpr& expr,
    const PackEvalIndex& packIndex,
    const std::unordered_map<std::string, int32_t>* letIndexMap) {
    if (expr.root != nullptr) {
        bindNodeSlots(*expr.root, packIndex, letIndexMap);
    }
}

} // namespace expr

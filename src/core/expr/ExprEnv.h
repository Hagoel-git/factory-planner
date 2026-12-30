#ifndef EXPRENV_H
#define EXPRENV_H

#include "core/expr/ExprDiagnostic.h"
#include "core/expr/ExprValue.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace expr {

// Compile-time contexts per §5.4 and §4.5
enum class ExprContext {
    // min, max, count, visible_if, allowed_if on a global (§3.2, §5.4):
    // allows game.*, global.*, and option (if allow_option is true).
    GlobalStatic,

    // visible_if on a profile (machine visibility) or machine (§2.7, §4.1, §5.4):
    // allows game.*, global.*, and machine.* only.
    MachineVisibility,

    // recipe_visible_if on a profile or visible_if on a recipe (§2.8, §4.1, §5.4):
    // allows game.*, global.*, and recipe.* only.
    RecipeVisibility,

    // recipe_picker tabs.custom[].match, filters[].match, row_meta[].expr/visible_if,
    // and sorts[].expr: allows game.*, global.*, recipe.*, and option (if allow_option
    // is true, e.g. enum filters where option has type Option<S>).
    RecipePickerFilter,

    // min, max, count, visible_if, allowed_if on a node parameter (§3.1, §5.4):
    // allows game.*, global.*, machine.*, recipe.*, earlier param.* in profile.params,
    // option (if allow_option is true), and port.* excluding port.resource (if allow_port_in_static is true).
    ParamStatic,

    // let and requires expressions (§4.1, §4.5 steps 2-3, §5.4):
    // allows game.*, global.*, machine.*, recipe.*, profile param.*, let variables.
    PreSolveLet,

    // craft_time expression (§4.1, §4.5 step 4, §5.4):
    // same scope as PreSolveLet (craft_time itself is not yet in scope).
    PreSolveCraftTime,

    // extra_ports (enabled, amount, resource_expr) and linear/enabled metric formulas
    // (enabled, per_machine, per_craft) (§4.3, §4.5 steps 6-7, §5.4, §6.2):
    // allows PreSolveLet scope + craft_time.
    PreSolveAfterCraftTime,

    // recipe port resource_expr (§2.8, §4.5 step 5, §5.4, §5.5):
    // allows PreSolveAfterCraftTime + port.* excluding port.resource
    // (port.base_resource allowed iff port_has_base_resource is true).
    RecipePortResourceExpr,

    // profile input_amount, output_amount, port_enabled, input_enabled, output_enabled,
    // and recipe port enabled, amount_expr (§4.1, §4.4, §4.5 step 5, §5.4, §5.5):
    // allows PreSolveAfterCraftTime + all port.* including port.resource.
    RecipePortFormula,

    // post-solve metric value formula (§5.4, §6.2, §7.6):
    // allows PreSolveAfterCraftTime + node.machines, node.crafts (no port.*).
    PostSolveMetricValue,

    // totals_sections / panels[] node filter expressions (ADD-3 §5):
    // allows game.*, global.*, machine.*, recipe.*, node.machines, node.crafts,
    // and cross-profile safe param.* (any declared parameter; missing params on a
    // node's profile evaluate safely as unset/null without runtime ERROR).
    PanelNodeFilter,

    // Pure scalar user math expression (ADD-4 / D-UI-8):
    // allows numeric literals, arithmetic (+ - * / % ^ unary -), parentheses, and scalar
    // math built-ins only (no entity roots, variables, strings, or booleans).
    UserMath
};

enum class AttrType {
    Number,
    Bool,
    String
};

inline ExprType attrTypeToExprType(AttrType t) {
    switch (t) {
        case AttrType::Number:
            return ExprType::number();
        case AttrType::Bool:
            return ExprType::boolean();
        case AttrType::String:
            return ExprType::string();
    }
    return ExprType::number();
}

enum class TableKind {
    Array,
    Object
};

struct OptionSetCompileInfo {
    std::vector<std::string> option_keys;
    std::unordered_map<std::string, AttrType> attrs;

    bool hasKey(std::string_view key) const {
        for (const auto& k : option_keys) {
            if (k == key) {
                return true;
            }
        }
        return false;
    }
};

struct ParamCompileInfo {
    ExprType type;
    bool allow_none = false;
};

struct CompileEnv {
    ExprContext context = ExprContext::PreSolveLet;

    // Declared attributes per entity kind (§2.5)
    std::unordered_map<std::string, AttrType> game_attrs;
    std::unordered_map<std::string, AttrType> machine_attrs;
    std::unordered_map<std::string, AttrType> recipe_attrs;
    std::unordered_map<std::string, AttrType> port_attrs;
    std::unordered_map<std::string, AttrType> resource_attrs;

    // Option sets, tables, and known resource IDs
    std::unordered_map<std::string, OptionSetCompileInfo> option_sets;
    std::unordered_map<std::string, TableKind> tables;
    std::unordered_set<std::string> resources;

    // Declared parameters and globals (§3.1, §3.2)
    std::unordered_map<std::string, ParamCompileInfo> parameters;
    std::unordered_map<std::string, ParamCompileInfo> globals;

    // Profile parameter scoping (§3.1, §4.1, §5.4, V-EXPR-5):
    // When check_profile_params is true, param.x must appear in profile_params
    // (and if max_param_index is set, at index < *max_param_index).
    // When check_profile_params is false (standalone parameter check before profile binding),
    // param.x only needs to exist in parameters (and not self-reference current_param_id).
    bool check_profile_params = true;
    std::vector<std::string> profile_params;
    std::optional<size_t> max_param_index;
    std::string current_param_id;
    std::string current_global_id;
    std::string profile_id;

    // Known let variables and their resolved types in the current profile
    std::unordered_map<std::string, ExprType> let_types;

    // Context-specific bindings
    bool allow_option = false;            // True inside allowed_if
    ExprType option_type;                 // Option<S> (for enum/slots) or Resource (for resource_choice)
    bool allow_port_in_static = false;    // True inside visible_if / allowed_if of a resource_choice param
    bool port_has_base_resource = false;  // True when the recipe port declares static "res"

    // Optional per-load budget for Levenshtein "did you mean" suggestions (capped at 25)
    SuggestionBudget* suggestion_budget = nullptr;
};

struct MachineEvalInfo {
    std::string id;
    double speed = 1.0;
    std::unordered_map<std::string, EvalValue> attrs;
    // Optional non-owning pointer for zero-copy batch evaluation.
    const std::unordered_map<std::string, EvalValue>* attrs_ptr = nullptr;
};

struct RecipeEvalInfo {
    std::string id;
    double time = 1.0;
    double time_raw = 1.0;
    double input_items_total = 0.0;
    double input_fluids_total = 0.0;
    double output_items_total = 0.0;
    double output_fluids_total = 0.0;
    std::unordered_map<std::string, EvalValue> attrs;
    // Optional non-owning pointer for zero-copy batch evaluation over large recipe catalogs.
    const std::unordered_map<std::string, EvalValue>* attrs_ptr = nullptr;
};

struct PortEvalInfo {
    std::string dir = "in";
    double amount = 0.0;
    double chance = 1.0;
    double catalyst = 0.0;
    double index = 0.0;
    std::optional<std::string> base_resource;
    std::optional<std::string> resource;
    std::unordered_map<std::string, EvalValue> attrs;
    // Optional non-owning pointer for zero-copy batch evaluation.
    const std::unordered_map<std::string, EvalValue>* attrs_ptr = nullptr;
};

struct NodeEvalInfo {
    double machines = 0.0;
    double crafts = 0.0;
};

struct ResourceEvalData {
    std::unordered_set<std::string> tags;
    std::unordered_map<std::string, EvalValue> attrs;
};

struct OptionSetEvalData {
    std::unordered_map<std::string, EvalValue> attr_defaults;
    std::unordered_map<std::string, std::unordered_map<std::string, EvalValue>> option_attrs;
};

struct PackEvalIndex {
    struct IndexedOptionSet {
        std::string id;
        std::vector<std::string> option_keys;
        std::unordered_map<std::string, int32_t> key_to_opt_idx;
        size_t num_attrs = 0;
        std::unordered_map<std::string, int32_t> attr_name_to_idx;
        std::vector<FastVal> attr_defaults; // size == num_attrs
        std::vector<FastVal> flat_attrs;    // size == option_keys.size() * num_attrs
    };

    // Stable storage for any string values referenced by FastVal::stringPtr
    std::deque<std::string> owned_strings;

    std::unordered_map<std::string, int32_t> game_attr_index;
    std::vector<FastVal> game_attrs;

    std::unordered_map<std::string, int32_t> machine_attr_index;
    std::vector<FastVal> machine_attr_defaults;

    std::unordered_map<std::string, int32_t> recipe_attr_index;
    std::vector<FastVal> recipe_attr_defaults;

    std::unordered_map<std::string, int32_t> port_attr_index;
    std::vector<FastVal> port_attr_defaults;

    std::unordered_map<std::string, int32_t> resource_attr_index;
    std::vector<FastVal> resource_attr_defaults;

    std::vector<IndexedOptionSet> option_sets;
    std::unordered_map<std::string, int32_t> option_set_index;

    std::vector<std::string> resource_ids;
    std::unordered_map<std::string, int32_t> resource_id_index;
    std::vector<std::unordered_set<std::string>> resource_tags;
    std::vector<std::vector<FastVal>> resource_fast_attrs; // sparse attr_id-tagged

    std::vector<std::vector<double>> array_tables;
    std::unordered_map<std::string, int32_t> array_table_index;

    std::vector<std::unordered_map<std::string, double>> object_tables;
    std::unordered_map<std::string, int32_t> object_table_index;

    std::unordered_map<std::string, int32_t> param_index;
    std::unordered_map<std::string, int32_t> global_index;

    const std::string* internString(const std::string& s) {
        owned_strings.push_back(s);
        return &owned_strings.back();
    }

    FastVal toFastVal(const EvalValue& ev) {
        if (ev.isNumber()) return FastVal::number(ev.asNumber());
        if (ev.isBool()) return FastVal::boolean(ev.asBool());
        if (ev.isString()) return FastVal::stringPtr(internString(ev.asString()));
        if (ev.isOption()) {
            const auto& ov = ev.asOption();
            auto sit = option_set_index.find(ov.option_set);
            int32_t setIdx = (sit != option_set_index.end()) ? sit->second : -1;
            int32_t optIdx = -1;
            if (setIdx >= 0 && ov.key.has_value()) {
                auto oit = option_sets[static_cast<size_t>(setIdx)].key_to_opt_idx.find(*ov.key);
                if (oit != option_sets[static_cast<size_t>(setIdx)].key_to_opt_idx.end()) {
                    optIdx = oit->second;
                }
            }
            return FastVal::indexedOption(setIdx, optIdx);
        }
        if (ev.isResource()) {
            const auto& rv = ev.asResource();
            int32_t resIdx = -1;
            if (rv.id.has_value()) {
                auto rit = resource_id_index.find(*rv.id);
                if (rit != resource_id_index.end()) {
                    resIdx = rit->second;
                }
            }
            return FastVal::indexedResource(resIdx);
        }
        return FastVal::unset();
    }
};

struct EvalEnv {
    // Optional non-owning pointer to an immutable pack-level EvalEnv. When set,
    // ExprEvaluator reads pack-level tables (game_ticks_per_second, game_attrs,
    // *_attr_defaults, resources, option_sets, array_tables, object_tables)
    // from *base instead of copying them into per-evaluation EvalEnv instances.
    const EvalEnv* base = nullptr;

    // Immutable pack-level flat index (owned ONLY on GamePackage::base_eval_env;
    // child EvalEnvs read packEnv().pack_index with zero shared_ptr refcount churn).
    std::shared_ptr<const PackEvalIndex> owned_pack_index;
    const PackEvalIndex* pack_index = nullptr;

    const EvalEnv& packEnv() const {
        return base != nullptr ? *base : *this;
    }

    static EvalEnv withBase(const EvalEnv& baseEnv) {
        EvalEnv env;
        env.base = &baseEnv;
        return env;
    }

    double game_ticks_per_second = 20.0;
    std::unordered_map<std::string, EvalValue> game_attrs;

    // Attribute defaults (§2.5) used when an entity omits an attribute override
    std::unordered_map<std::string, EvalValue> machine_attr_defaults;
    std::unordered_map<std::string, EvalValue> recipe_attr_defaults;
    std::unordered_map<std::string, EvalValue> port_attr_defaults;
    std::unordered_map<std::string, EvalValue> resource_attr_defaults;

    MachineEvalInfo machine;
    RecipeEvalInfo recipe;
    PortEvalInfo port;
    NodeEvalInfo node;

    std::unordered_map<std::string, EvalValue> globals;
    // Optional non-owning pointer for zero-copy evaluation against immutable ResolvedGlobals.
    const std::unordered_map<std::string, EvalValue>* globals_ptr = nullptr;
    std::unordered_map<std::string, EvalValue> params;
    std::unordered_map<std::string, EvalValue> lets;

    // Optional flat indexed fast-path buffers (nullptr => fallback to string maps above)
    const FastVal* globals_fast = nullptr;
    size_t globals_fast_count = 0;

    const FastVal* params_fast = nullptr;
    const uint32_t* params_fast_gen = nullptr;
    uint32_t params_fast_cur_gen = 0;
    size_t params_fast_count = 0;

    const FastVal* lets_fast = nullptr;
    size_t lets_fast_count = 0;

    const FastVal* machine_fast_attrs = nullptr;
    size_t machine_fast_attrs_count = 0;
    const std::string* machine_id_ptr = nullptr;

    const FastVal* recipe_fast_attrs = nullptr;
    size_t recipe_fast_attrs_count = 0;
    const std::string* recipe_id_ptr = nullptr;

    const FastVal* port_fast_attrs = nullptr;
    size_t port_fast_attrs_count = 0;
    const std::string* port_dir_ptr = nullptr;
    int32_t port_base_res_idx = -2; // -2 = fallback to port.base_resource, -1 = null, >=0 = res_idx
    int32_t port_res_idx = -2;      // -2 = fallback to port.resource, -1 = null, >=0 = res_idx

    double craft_time = 1.0;
    std::optional<EvalValue> option_value; // Bound during allowed_if evaluation
    bool has_fast_option_value = false;
    FastVal fast_option_value;
    // When true (PanelNodeFilter), missing param.* entries evaluate safely as unset/null
    // instead of returning an unbound-parameter runtime ERROR.
    bool cross_profile_safe_params = false;

    std::unordered_map<std::string, ResourceEvalData> resources;
    std::unordered_map<std::string, OptionSetEvalData> option_sets;

    std::unordered_map<std::string, std::vector<double>> array_tables;
    std::unordered_map<std::string, std::unordered_map<std::string, double>> object_tables;
};

} // namespace expr

#endif // EXPRENV_H

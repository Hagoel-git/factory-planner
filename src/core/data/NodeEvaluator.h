#ifndef NODEEVALUATOR_H
#define NODEEVALUATOR_H

#include "core/data/GameDataV4.h"

#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace gamedata {

// Resolves project-wide `global.*` parameters in topological dependency order of their
// static expressions (§3.2, §4.5).
// A global's WARNING, BLOCKED, or ERROR status is recorded per global and only propagates
// to nodes whose evaluated expressions actually reference that global.
ResolvedGlobals resolveProjectGlobals(
    const GamePackage& pkg,
    const std::unordered_map<std::string, ParamValue>& storedGlobals = {},
    const std::unordered_set<std::string>& invalidRawGlobalIds = {});

// Evaluates picker-only visibility bitmasks for all machines and recipes against `globals`.
// Returns an O(1) `all_visible = true` result when no profile, machine, or recipe defines
// `visible_if` or `recipe_visible_if`.
EntityVisibility evaluateEntityVisibility(
    const GamePackage& pkg,
    const ResolvedGlobals& globals,
    uint64_t revision = 1);

// Returns true iff `machineId` is visible in pickers AND its profile's `recipe_visible_if`
// (if any) permits `recipeId` under `globals`.
bool isMachineVisibleForRecipe(
    const GamePackage& pkg,
    const EntityVisibility& visibility,
    const ResolvedGlobals& globals,
    std::string_view machineId,
    std::string_view recipeId);

// Fast pre-resolved pointer overload for hot loops.
bool isMachineVisibleForRecipe(
    const GamePackage& pkg,
    const EntityVisibility& visibility,
    const ResolvedGlobals& globals,
    uint32_t machineIdx,
    const Profile* profile,
    const Recipe& recipe);

// Conservative machine-level option pre-filter for Enum parameters:
// keeps every option key that is not provably forbidden by `pdef.allowed_if` for
// `machine`/`profile`/`globals` (ignoring recipe-, port-, and param-dependent subtrees).
std::vector<std::string> filterAllowedOptionKeysForMachine(
    const GamePackage& pkg,
    const Machine& machine,
    const Profile& profile,
    const ParameterDef& pdef,
    const ResolvedGlobals& globals,
    std::span<const std::string> candidateKeys);

// Resolves the initial §4.5 Step 1 parameter values for a new node or a newly added profile
// parameter on `(machineId, recipeId)` with empty stored parameters (§7.4), so new nodes start
// with valid allowed values and no fallback WARNING.
std::unordered_map<std::string, ParamValue> resolveInitialNodeParams(
    const GamePackage& pkg,
    std::string_view machineId,
    std::string_view recipeId,
    const ResolvedGlobals* globals = nullptr);

// Runs the 7-step pre-solve evaluation pipeline (§4.5) for a node with `(machineId, recipeId)`
// and stored parameter map `nodeParams`, returning a self-contained `NodeEval` (§7.1).
// Never throws exceptions; any runtime error sets `NodeEval::status = EvalStatus::ERROR`
// and locks all ports to 0.0 (`active = false`).
NodeEval evaluateNode(
    const GamePackage& pkg,
    std::string_view machineId,
    std::string_view recipeId,
    const std::unordered_map<std::string, ParamValue>& nodeParams,
    const ResolvedGlobals& globals,
    std::string_view nodeLabel = {},
    bool collectUi = true,
    bool linearMetricsOnly = false,
    bool collectPostSolveCache = true);

// Fast pre-resolved pointer overload avoiding machine/recipe/profile hash lookups.
NodeEval evaluateNode(
    const GamePackage& pkg,
    const Machine& machine,
    const Recipe& recipe,
    const Profile& profile,
    const std::unordered_map<std::string, ParamValue>& nodeParams,
    const ResolvedGlobals& globals,
    std::string_view nodeLabel = {},
    bool collectUi = true,
    bool linearMetricsOnly = false,
    bool collectPostSolveCache = true);

struct FastEvaluatedPort {
    const std::string* slot_key = nullptr;
    uint32_t res_idx = 0;
    bool is_input = true;
    bool is_extra = false;
    double amount_per_craft = 0.0;
};

struct FastEvaluatedMetric {
    uint32_t metric_idx = UINT32_MAX;
    MetricFormKind form = MetricFormKind::PerMachine;
    double coeff = 0.0;
};

// Reusable caller-owned scratch buffers for zero-allocation Stage C evaluation.
// Thread-safe as long as each thread owns its own NodeEvalScratch instance; GamePackage stays immutable.
struct NodeEvalScratch {
    expr::EvalEnv env;
    const expr::EvalEnv* bound_base = nullptr;
    std::vector<expr::FastVal> param_fast;       // sized pkg.parameters.size()
    std::vector<uint32_t> param_fast_gen;        // sized pkg.parameters.size()
    uint32_t param_gen = 0;
    std::vector<uint32_t> failed_param_gen;      // sized pkg.parameters.size()
    uint32_t failed_gen = 0;
    std::vector<expr::EvalValue> boxed_param_storage; // only for rare Slots params
    std::vector<expr::FastVal> let_fast;         // sized >= max profile let count
    expr::EvalValue eval_boxed_tmp;
    std::string eval_err_tmp;
    std::unordered_set<std::string> warned_globals;
    std::unordered_map<std::string, ParamValue> fallback_params_tmp;

    // Output of the most recent evaluateNodeFast() call:
    EvalStatus status = EvalStatus::OK;
    std::string first_error_msg;                 // Populated ONLY on BLOCKED/ERROR
    double craft_time_s = 0.0;
    bool has_boxed_param = false;
    std::vector<uint8_t> param_visible;          // aligned with profile.params
    std::vector<FastEvaluatedPort> active_ports;
    std::vector<FastEvaluatedMetric> linear_metrics;

    // Fallback storage used ONLY if pkg.base_eval_env.pack_index == nullptr
    NodeEval fallback_eval;
    bool used_fallback = false;
};

// Zero-allocation equivalent of evaluateNode(..., collectUi=false, linearMetricsOnly=true,
// collectPostSolveCache=false) using pre-indexed Stage 9 PackEvalIndex and caller-owned scratch.
// Falls back transparently to evaluateNode() for hand-built test packages without pack_index.
void evaluateNodeFast(
    const GamePackage& pkg,
    const Machine& machine,
    const Recipe& recipe,
    const Profile& profile,
    std::span<const std::pair<uint32_t, expr::FastVal>> paramOverrides,
    const ResolvedGlobals& globals,
    NodeEvalScratch& scratch);

// Convenience overload that resolves default project globals (`storedGlobals = {}`).
NodeEval evaluateNode(
    const GamePackage& pkg,
    std::string_view machineId,
    std::string_view recipeId,
    const std::unordered_map<std::string, ParamValue>& nodeParams = {},
    std::string_view nodeLabel = {});

struct EvaluatedExtraPortEntry {
    std::string resource_id;
    bool is_input = true;
    double amount_per_craft = 0.0;
};

// Evaluates active profile `extra_ports` for a single `(machineId, recipeId)` pair using
// default (empty) node parameters and `globals`, skipping UI dropdown metadata, recipe ports,
// and metrics. Returns only active extra ports with non-empty resources.
std::vector<EvaluatedPort> evaluateNodeExtraPorts(
    const GamePackage& pkg,
    std::string_view machineId,
    std::string_view recipeId,
    const ResolvedGlobals& globals);

// Batch-evaluates active profile `extra_ports` for one machine across `recipeIndices` using
// default (empty) node parameters and `globals`. Pre-evaluates machine-invariant parameters,
// lets, requires, and extra_port enable gates once per machine, invoking `onRecipeExtraPorts`
// for each visible recipe with >= 1 active extra port.
void evaluateMachineExtraPortsBatch(
    const GamePackage& pkg,
    const Machine& machine,
    std::span<const uint32_t> recipeIndices,
    const ResolvedGlobals& globals,
    const EntityVisibility* visibility,
    const std::function<void(uint32_t recipeIdx, const std::vector<EvaluatedExtraPortEntry>&)>&
        onRecipeExtraPorts,
    const std::unordered_map<std::string, ParamValue>* paramOverrides = nullptr);

// Evaluates post-solve metrics for a single node (§6.2, §7.6) given its pre-solve `NodeEval`
// and LP-solved `solvedMachines` (M_n) and `solvedCraftsPerSec` (crafts_n).
// If a post-solve `value` metric encounters a runtime error, only that metric entry is marked
// `EvalStatus::ERROR` (and excluded from totals) without altering solved LP port/wire flows.
NodeMetricsResult evaluateNodeMetrics(
    const GamePackage& pkg,
    std::string_view machineId,
    std::string_view recipeId,
    const NodeEval& nodeEval,
    double solvedMachines,
    double solvedCraftsPerSec,
    const ResolvedGlobals& globals = {},
    std::string_view nodeLabel = {});

// Aggregates post-solve metrics across all nodes in the graph (§6.1–§6.2, §7.6).
// Metrics with `aggregate: "none"` are omitted from the returned vector.
// Nodes in `BLOCKED`/`ERROR`, disabled metrics (`enabled == false`), and post-solve `value`
// metrics that failed with a runtime `ERROR` are excluded from aggregation.
std::vector<MetricTotal> aggregateMetricTotals(
    const GamePackage& pkg,
    std::span<const NodeMetricsResult> nodeResults);

// ============================================================================
// UI Core Extension Evaluation Helpers (ADD-3 §1, §3, §4)
// ============================================================================

struct ResolvedIconBadge {
    IconBadgePosition position = IconBadgePosition::BottomRight;
    std::string param_id;
    std::string option_set; // option_set id for options/<set>/<key>.png lookup
    std::string option_key; // selected option key
    std::string label;      // opt.badge_label (fallback: opt.label)
    std::string color;      // opt.badge_color ("#RRGGBB" or empty)
    std::string tooltip;    // opt.tooltip (optional)
    bool icon_only = false; // If true, suppress text pill fallback when option PNG is absent
};

struct ResolvedNodeIcon {
    std::string icon_id;          // "<machine>_<opt>" when icon_param resolves, else "<machine>"
    std::string fallback_icon_id; // Base "<machine>" when icon_id != machine.id, else ""
    std::vector<ResolvedIconBadge> badges;

    // Convenience mirrors of badges[0] when !badges.empty() (backward compatibility)
    bool has_badge = false;
    IconBadgePosition badge_position = IconBadgePosition::BottomRight;
    std::string badge_option_set; // option_set id for options/<set>/<key>.png lookup
    std::string badge_option_key; // selected option key
    std::string badge_label;      // opt.badge_label (fallback: opt.label)
    std::string badge_color;      // opt.badge_color ("#RRGGBB" or empty)
};

// Resolves dynamic machine icon variant and optional corner badge(s) from effective
// icon_param / icon_badge and pre-solve NodeEval parameter values (ADD-3 §1).
ResolvedNodeIcon resolveNodeIcon(
    const GamePackage& pkg,
    std::string_view machineId,
    const NodeEval& nodeEval,
    std::string_view recipeId = {},
    const ResolvedGlobals* globals = nullptr);

struct EvaluatedNodeViewBadge {
    NodeViewBadgeKind kind = NodeViewBadgeKind::Param;
    std::string param_id;
    std::string option_set;
    std::string option_key;
    BadgeIconRefKind icon_kind = BadgeIconRefKind::None;
    std::string icon_id;
    std::string text;
    std::string color;
    std::string tooltip;
    bool visible = true;
};

struct EvaluatedNodeViewRow {
    NodeViewRowKind kind = NodeViewRowKind::Param;
    std::string id; // param_id or metric_id
    std::string label;
    std::string text; // formatted expression result for Kind::Text
    bool visible = true;
};

struct EvaluatedNodeView {
    bool using_fallback = false;
    std::vector<EvaluatedNodeViewBadge> header_badges;
    std::vector<EvaluatedNodeViewRow> rows;
};

// Evaluates a profile's declarative `node_view` (or automatic built-in fallback when
// `profile.node_view` is omitted: ui.placement==Body params, display==Body metrics, setup).
EvaluatedNodeView evaluateNodeView(
    const GamePackage& pkg,
    std::string_view machineId,
    std::string_view recipeId,
    const NodeEval& nodeEval,
    const NodeMetricsResult* metricsResult = nullptr,
    double solvedMachines = 0.0,
    double solvedCraftsPerSec = 0.0,
    const ResolvedGlobals& globals = {});

// Evaluates a custom recipe_picker tab predicate for one recipe (fails open as false on error).
bool evaluateRecipePickerTabMatch(
    const GamePackage& pkg,
    const RecipePickerCustomTab& tab,
    const Recipe& recipe,
    const ResolvedGlobals& globals = {});

// Evaluates a recipe_picker enum filter predicate for one (recipe, optionKey) pair.
bool evaluateRecipePickerEnumFilter(
    const GamePackage& pkg,
    const RecipePickerFilterDef& filter,
    const Recipe& recipe,
    std::string_view optionKey,
    const ResolvedGlobals& globals = {});

// Evaluates a recipe_picker tristate filter boolean predicate for one recipe.
bool evaluateRecipePickerTristateFilter(
    const GamePackage& pkg,
    const RecipePickerFilterDef& filter,
    const Recipe& recipe,
    const ResolvedGlobals& globals = {});

// Evaluates a numeric recipe_picker expression (range filter or sort expression) for one recipe.
std::optional<double> evaluateRecipePickerNumberExpr(
    const GamePackage& pkg,
    const expr::CompiledExpr& compiled,
    const Recipe& recipe,
    const ResolvedGlobals& globals = {});

struct EvaluatedRecipeRowMeta {
    std::string label;
    std::string text;
    bool visible = false;
};

// Evaluates `recipe_picker.row_meta` badges for a single visible recipe row.
std::vector<EvaluatedRecipeRowMeta> evaluateRecipePickerRowMeta(
    const GamePackage& pkg,
    const Recipe& recipe,
    const ResolvedGlobals& globals = {});

// Evaluates a cross-profile `PanelNodeFilter` boolean predicate (`totals_sections` / `panels[]`,
// ADD-3 §5) for one node. Missing `param.*` entries on the node's profile evaluate safely as
// unset/null without producing runtime errors; evaluation failures fail closed as `false`.
bool evaluatePanelNodeFilter(
    const GamePackage& pkg,
    const BoolOrExpr& filter,
    std::string_view machineId,
    std::string_view recipeId,
    const NodeEval* nodeEval,
    double solvedMachines,
    double solvedCraftsPerSec,
    const ResolvedGlobals& globals = {});

// Evaluates a global-only `visible_if` predicate on `totals_sections[]`, `panels[]`, or
// `panel.sections[]` (`game.*`, `global.*`). Fails closed as `false` if a referenced global
// is in `ERROR`/`BLOCKED` or evaluation fails.
bool evaluatePanelVisibility(
    const GamePackage& pkg,
    const BoolOrExpr& visibleIf,
    const ResolvedGlobals& globals = {});

} // namespace gamedata

#endif // NODEEVALUATOR_H

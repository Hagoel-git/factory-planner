#ifndef PRODUCTIONGENERATOR_H
#define PRODUCTIONGENERATOR_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "common/NumberFormat.h"
#include "core/data/GameDataV4.h"
#include "core/data/RecipeSearchIndex.h"
#include "core/graph/GraphLayout.h"
#include "core/graph/GraphMath.h"

class FactoryGraph;
class FactorySolver;

namespace generator_detail {
struct GenerateContext;
}

// ============================================================================
// Production Generator Request & Diagnostic Types (Spec Part 2, §2.1 & §2.4)
// ============================================================================

enum class GeneratorObjectiveKind : uint8_t {
    Balanced,            // Default: minimize raw inputs with scale-calibrated machine regularization
    MinimizeRawInputs,   // Strictly minimize weighted external/raw input consumption
    MinimizeMachines,    // Minimize discrete built machine count sum(ceil(M_k))
    MinimizeNodes,       // Minimize distinct active recipe node count sum(y_k)
    MinimizeMetric,      // Minimize gross positive consumption of a pack linear metric (e.g. power, eut)
    MinimizeByproducts,  // Minimize unconsumed excess & disposal waste
    CustomWeighted       // User-configured linear combination in Advanced Weights
};

enum class GeneratorMilpStatus : uint8_t {
    Skipped,             // MILP disabled (enable_milp = false) or not run
    Optimal,             // MILP solved to proven optimality within relative gap
    FeasibleTimeLimit,   // MILP hit time limit and returned best feasible incumbent
    FallbackToLp         // MILP unavailable or failed to find feasible solution; fell back to LP
};

inline const char* generatorMilpStatusToString(GeneratorMilpStatus status) {
    switch (status) {
        case GeneratorMilpStatus::Skipped:           return "SKIPPED";
        case GeneratorMilpStatus::Optimal:           return "OPTIMAL";
        case GeneratorMilpStatus::FeasibleTimeLimit: return "FEASIBLE_TIME_LIMIT";
        case GeneratorMilpStatus::FallbackToLp:
        default:                                     return "FALLBACK_TO_LP";
    }
}

enum class GeneratorByproductPolicy : uint8_t {
    AllowWithPenalty,    // Default: excess allowed, minimized in Stage 2 tie-break
    MinimizeStrict,      // Promotes byproduct minimization aggressively (Stage 1 = byproducts)
    ForbidExcess         // Hard s_i = 0 for all non-target resources (must recycle or sink)
};

enum class GeneratorTargetMode : uint8_t {
    Fixed,               // Require exact canonical_rate_per_s (> 0)
    CoProduct            // Auto-harvest refined co-product without forcing extra primary ore
};

struct GeneratorTargetSpec {
    std::string resource_id;
    std::string rate_expr;                                      // Optional formula source of truth, e.g. "144*16"
    gamedata::RateUnit rate_unit = gamedata::RateUnit::PerMinute;
    double canonical_rate_per_s = 0.0;                          // Derived cache (> 0 when Fixed)
    GeneratorTargetMode mode = GeneratorTargetMode::Fixed;
};

enum class GeneratorInputPriority : uint8_t {
    Free,       // 0.0x cost multiplier (ignore this input in raw minimization)
    Abundant,   // 0.1x cost multiplier (prefer consuming this input)
    Normal,     // 1.0x default cost multiplier
    Scarce,     // 5.0x cost multiplier (conserve / prefer recycling)
    Precious    // 25.0x cost multiplier (strongly prioritize recycling / alternatives)
};

inline double generatorInputPriorityMultiplier(GeneratorInputPriority p) {
    switch (p) {
        case GeneratorInputPriority::Free:     return 0.0;
        case GeneratorInputPriority::Abundant: return 0.1;
        case GeneratorInputPriority::Normal:   return 1.0;
        case GeneratorInputPriority::Scarce:   return 5.0;
        case GeneratorInputPriority::Precious: return 25.0;
    }
    return 1.0;
}

inline const char* generatorInputPriorityLabel(GeneratorInputPriority p) {
    switch (p) {
        case GeneratorInputPriority::Free:     return "Free (0x)";
        case GeneratorInputPriority::Abundant: return "Abundant (0.1x)";
        case GeneratorInputPriority::Normal:   return "Normal (1x)";
        case GeneratorInputPriority::Scarce:   return "Scarce (5x)";
        case GeneratorInputPriority::Precious: return "Precious (25x)";
    }
    return "Normal (1x)";
}

inline const char* generatorInputPriorityBadge(GeneratorInputPriority p) {
    switch (p) {
        case GeneratorInputPriority::Free:     return "0x";
        case GeneratorInputPriority::Abundant: return "0.1x";
        case GeneratorInputPriority::Normal:   return "1x";
        case GeneratorInputPriority::Scarce:   return "5x";
        case GeneratorInputPriority::Precious: return "25x";
    }
    return "1x";
}

struct GeneratorInputSpec {
    std::string resource_id;
    bool enabled = true;                                        // false == hard limit 0 (disabled)
    bool unlimited = true;                                      // Ignored when !enabled
    std::string limit_expr;                                     // Optional formula source of truth when !unlimited
    gamedata::RateUnit limit_unit = gamedata::RateUnit::PerMinute;
    double canonical_limit_per_s = 0.0;                         // Derived cache (>= 0)
    std::optional<double> custom_cost_weight;                   // Optional Advanced override (default = auto)
    bool auto_added_raw = false;                                // UI tag: auto-populated from pack raw resources
    GeneratorInputPriority priority = GeneratorInputPriority::Normal; // Inline relative cost multiplier
};

enum class GeneratorBlacklistKind : uint8_t {
    Recipe,
    Machine,
    ResourceInput   // Synchronized with GeneratorInputSpec::enabled = false (limit 0)
};

struct GeneratorBlacklistEntry {
    GeneratorBlacklistKind kind = GeneratorBlacklistKind::Recipe;
    std::string id;                // recipe_id, machine_id, or resource_id
    std::string display_name;      // Cached human label for Blacklist tab
    uint64_t seq = 0;              // Monotonic sequence (newest-first display + Undo Last)

    bool operator==(const GeneratorBlacklistEntry&) const = default;
};

struct GeneratorAdvancedWeights {
    double raw_input_weight = 1.0;
    double machine_weight = 0.0;
    double metric_weight = 0.0;
    double byproduct_weight = 0.1;
    bool normalize_resource_kinds = true; // Scales fluid/gas vs item magnitudes automatically
};

struct GeneratorPickerFilters {
    std::unordered_map<std::string, std::string> enum_filters;
    std::unordered_map<std::string, gamedata::RecipePickerTristate> tristate_filters;
    std::unordered_map<std::string, gamedata::RecipePickerRangeValue> range_filters;

    bool empty() const {
        return enum_filters.empty() && tristate_filters.empty() && range_filters.empty();
    }

    size_t activeCount() const {
        size_t n = 0;
        for (const auto& [_, v] : enum_filters) {
            if (!v.empty()) ++n;
        }
        for (const auto& [_, v] : tristate_filters) {
            if (v != gamedata::RecipePickerTristate::Any) ++n;
        }
        for (const auto& [_, v] : range_filters) {
            if (v.active()) ++n;
        }
        return n;
    }

    void clear() {
        enum_filters.clear();
        tristate_filters.clear();
        range_filters.clear();
    }

    bool operator==(const GeneratorPickerFilters&) const = default;
};

struct GeneratorRequest {
    std::vector<GeneratorTargetSpec> targets;
    std::vector<GeneratorInputSpec> inputs;        // User-added intermediates + capped/disabled raws
    std::vector<GeneratorBlacklistEntry> blacklist;
    uint64_t next_blacklist_seq = 1;

    GeneratorObjectiveKind objective = GeneratorObjectiveKind::Balanced;
    std::string objective_metric_id;               // Used when objective == MinimizeMetric or CustomWeighted
    GeneratorByproductPolicy byproduct_policy = GeneratorByproductPolicy::AllowWithPenalty;
    std::unordered_set<std::string> forbid_excess_resources; // Per-resource surgical excess=0 overrides
    GeneratorAdvancedWeights weights;

    bool auto_raw_inputs = true;                   // G2: pack natural raws unlimited unless capped/0
    bool avoid_duplication_loops = false;          // Opt-in Auto-Raw Farkas guard against net-positive matter duplication loops
    bool allow_disposal_sinks = true;              // Permit out=[] sink recipes for unwanted byproducts
    bool include_extractor_nodes = false;          // false = ResourceSource terminals; true = in=[] machines
    bool preferred_machines_only = false;          // Restrict to graph.preferredMachines when matched

    // Pack-declared recipe_picker filter selections (e.g. GTNH Max Tier / Cleanroom, Satisfactory Alternates)
    GeneratorPickerFilters picker_filters;

    // Optional generator-wide default node parameter overrides (e.g. voltage_tier="hv", clock=100)
    std::unordered_map<std::string, gamedata::ParamValue> default_param_overrides;

    // Pareto (Auto) tier-aware enum parameter expansion:
    // - When auto_expand_tier_enums is true, un-overridden progression-tier enum parameters
    //   without a fixed pack default (e.g. GTNH voltage_tier / multi_voltage_tier) automatically
    //   expand across allowed options capped by any active progression-tier global.
    // - auto_enum_params explicitly opts any Enum parameter into Pareto (Auto) expansion.
    // - fixed_default_enum_params explicitly pins an auto-eligible Enum parameter to its single
    //   pack default (resolveInitialNodeParams) without fixing a specific option key.
    bool auto_expand_tier_enums = true;
    std::unordered_set<std::string> auto_enum_params;
    std::unordered_set<std::string> fixed_default_enum_params;

    // Layout options used to arrange the preview graph immediately (anchored at (0, 0))
    AutoLayoutOptions layout_options;

    // Display formatting preferences mirrored onto the preview graph and diagnostic messages
    std::optional<gamedata::RateUnit> display_rate_unit;
    numfmt::DisplayPrecision display_precision = numfmt::DisplayPrecision::Auto;

    // G11: Discrete Simplicity & Node-Count MILP controls (defaults calibrated empirically)
    static constexpr double kDefaultSimplicityTolerance = 0.05;
    static constexpr double kDefaultMilpNodeWeight = 4.0;
    static constexpr int kDefaultMilpTimeLimitMs = 1500;
    static constexpr double kDefaultMilpRelativeGap = 0.002;

    double simplicity_tolerance = kDefaultSimplicityTolerance; // Fractional primary slack tau in [0, 0.5]
    bool enable_milp = true;                                   // Discrete built-machine / node-count MILP
    double milp_node_weight = kDefaultMilpNodeWeight;          // Internal Stage 3 node weight lambda
    int milp_time_limit_ms = kDefaultMilpTimeLimitMs;          // MILP wall-clock budget (ms)
    double milp_relative_gap = kDefaultMilpRelativeGap;        // Relative MIP optimality gap

    // Optional diagnostic capture for CLI / debugging (--trace-cone). Zero overhead when false.
    bool capture_cone_trace = false;
};

enum class GeneratorStatus : uint8_t {
    Success,
    Infeasible,
    Cancelled,
    InvalidRequest,
    Error
};

inline const char* generatorStatusToString(GeneratorStatus status) {
    switch (status) {
        case GeneratorStatus::Success:        return "SUCCESS";
        case GeneratorStatus::Infeasible:     return "INFEASIBLE";
        case GeneratorStatus::Cancelled:      return "CANCELLED";
        case GeneratorStatus::InvalidRequest: return "INVALID_REQUEST";
        case GeneratorStatus::Error:
        default:                              return "ERROR";
    }
}

enum class GeneratorFixKind : uint8_t {
    ReenableRecipe,          // Remove recipe_id from blacklist
    ReenableMachine,         // Remove machine_id from blacklist
    EnableInputResource,     // Set input resource enabled = true (unlimited)
    RaiseInputLimit,         // Set input resource limit to suggested_value
    ScaleTargetsToMax,       // Multiply all target rates by suggested_value (max_saturation)
    AllowByproductExcess,    // Switch ByproductPolicy -> AllowWithPenalty
    EnableDisposalSinks,     // Set allow_disposal_sinks = true
    ClearPickerFilters       // Clear active recipe_picker filters
};

struct GeneratorFixAction {
    GeneratorFixKind kind = GeneratorFixKind::ReenableRecipe;
    std::string target_id;
    std::string label;                  // Button text, e.g. "Raise Iron Ore limit to 180/min"
    double suggested_value = 0.0;       // Canonical rate (/s) or saturation fraction in [0, 1]

    bool operator==(const GeneratorFixAction&) const = default;
};

struct GeneratorDiagnostic {
    std::string summary;                // Plain-language explanation
    std::string detail;                 // Root-cause chain / numbers
    std::vector<GeneratorFixAction> fixes;
};

struct GeneratorInfeasibilityReport {
    int tier = 0;                       // 1 = structural reachability, 2 = elastic/max-achievable LP, 3 = conflict
    double max_achievable_saturation = 0.0;
    std::vector<GeneratorDiagnostic> diagnostics;

    bool empty() const { return diagnostics.empty(); }
};

struct GeneratorActiveRecipeSummary {
    uint32_t recipe_idx = 0;
    std::string recipe_id;
    std::string machine_id;
    double crafts_per_s = 0.0;
    double machine_count = 0.0;
    uint64_t graph_node_id = static_cast<uint64_t>(-1);
};

struct GeneratorResourceRate {
    std::string resource_id;
    double rate_per_s = 0.0;
    bool is_natural_raw = false;
    bool is_coproduct = false;
};

struct GeneratorConeTraceRecipe {
    uint32_t recipe_idx = 0;
    std::string recipe_id;
    uint32_t dist = 0;
    size_t mandatory_input_count = 0;
    size_t param_input_group_count = 0;
    size_t static_input_count = 0;
    bool is_extractor = false;
    bool is_disposal = false;
};

struct GeneratorConeTraceTargetDist {
    std::string resource_id;
    uint32_t dist = 0;
    bool reachable = false;
};

struct GeneratorConeTrace {
    bool large_cone_mode = false;
    size_t widening_tier = 0;
    size_t stratified_hub_resources = 0;
    size_t blocked_eval_pruned_recipes = 0;
    size_t recycling_enrichment_recipes = 0;
    uint32_t max_target_dist = 0;
    size_t unreached_targets_in_fwd_bfs = 0;
    size_t zero_dist_recipe_count = 0;
    size_t zero_dist_param_only_recipe_count = 0;
    std::vector<GeneratorConeTraceTargetDist> target_dists;
    std::vector<GeneratorConeTraceRecipe> zero_dist_recipes_sample;
    std::vector<GeneratorConeTraceRecipe> final_cone_recipes;
    size_t lp_row_count = 0;
    size_t lp_col_count = 0;
    double lp_min_row_scale = 0.0;
    double lp_max_row_scale = 0.0;
    double lp_min_col_scale = 0.0;
    double lp_max_col_scale = 0.0;
};

struct GeneratorStats {
    size_t total_pack_recipes = 0;
    size_t backward_cone_recipes = 0;
    size_t forward_cone_recipes = 0;
    size_t final_cone_recipes = 0;
    size_t evaluated_candidates = 0;
    size_t enum_expanded_candidates = 0;
    size_t active_recipes = 0;
    size_t strict_pruned_recipes = 0;
    size_t recycling_enrichment_recipes = 0;
    size_t wysiwyg_pin_iterations = 0;
    size_t wysiwyg_pins_added = 0;
    bool large_cone_mode = false;

    double index_time_ms = 0.0;
    double prune_time_ms = 0.0;
    double eval_time_ms = 0.0;
    double lp_time_ms = 0.0;
    double milp_time_ms = 0.0;
    double synthesize_time_ms = 0.0;
    double layout_time_ms = 0.0;
    double total_time_ms = 0.0;

    GeneratorMilpStatus milp_status = GeneratorMilpStatus::Skipped;
    std::string milp_solver_name;
    size_t milp_surviving_candidates = 0;
};

struct GeneratorResult {
    GeneratorStatus status = GeneratorStatus::Error;
    std::string error_message;

    std::unique_ptr<FactoryGraph> preview_graph;
    std::unique_ptr<FactorySolver> preview_solver;
    Rect preview_bounding_box{};

    std::vector<GeneratorActiveRecipeSummary> active_recipes;
    std::vector<GeneratorResourceRate> used_inputs;
    std::vector<GeneratorResourceRate> produced_targets;
    std::vector<GeneratorResourceRate> excess_byproducts;
    std::vector<gamedata::MetricTotal> total_metrics;

    double total_machines = 0.0;
    double total_built_machines = 0.0;
    double lp_primary_objective = 0.0;
    double lp_stage1_objective = 0.0;
    double primary_overhead_pct = 0.0;
    bool wysiwyg_verified = false;
    double wysiwyg_max_rel_error = 0.0;

    GeneratorInfeasibilityReport infeasibility;
    GeneratorStats stats;
    std::optional<GeneratorConeTrace> cone_trace;

    GeneratorResult() = default;
    GeneratorResult(GeneratorResult&&) noexcept = default;
    GeneratorResult& operator=(GeneratorResult&&) noexcept = default;
    GeneratorResult(const GeneratorResult&) = delete;
    GeneratorResult& operator=(const GeneratorResult&) = delete;
    ~GeneratorResult();
};

// ============================================================================
// Stage A: Lazy Cached CatalogIncidenceIndex (§2.2)
// ============================================================================

struct LinearMetricInfo {
    std::string metric_id;
    std::string label;
    std::string unit;
};

class CatalogIncidenceIndex {
public:
    static CatalogIncidenceIndex build(
        const gamedata::GamePackage& pkg,
        const gamedata::ResolvedGlobals& globals,
        uint64_t globalsRevision = 1,
        const std::atomic<bool>* cancelFlag = nullptr);

    bool empty() const { return m_resourceCount == 0 && m_recipeCount == 0; }
    bool cancelled() const { return m_cancelled; }
    uint64_t globalsRevision() const { return m_globalsRevision; }
    size_t resourceCount() const { return m_resourceCount; }
    size_t recipeCount() const { return m_recipeCount; }
    double buildTimeMs() const { return m_buildTimeMs; }

    bool isNaturalRaw(uint32_t resIdx) const {
        return resIdx < m_isNaturalRaw.size() && m_isNaturalRaw[resIdx] != 0;
    }
    bool isNaturalRaw(std::string_view resId) const;
    bool isExplicitRaw(uint32_t resIdx) const {
        return resIdx < m_isExplicitRaw.size() && m_isExplicitRaw[resIdx] != 0;
    }
    bool isExplicitRaw(std::string_view resId) const;
    bool isRateInvariant(uint32_t resIdx) const {
        return resIdx < m_isRateInvariantRes.size() && m_isRateInvariantRes[resIdx] != 0;
    }
    bool packHasExtractors() const { return m_packHasExtractors; }

    bool isExtractorRecipe(uint32_t recipeIdx) const {
        return recipeIdx < m_isExtractorRecipe.size() && m_isExtractorRecipe[recipeIdx] != 0;
    }
    bool isStrictWorldExtractor(uint32_t recipeIdx) const {
        return recipeIdx < m_isStrictWorldExtractor.size() && m_isStrictWorldExtractor[recipeIdx] != 0;
    }
    bool isDisposalRecipe(uint32_t recipeIdx) const {
        return recipeIdx < m_isDisposalRecipe.size() && m_isDisposalRecipe[recipeIdx] != 0;
    }

    const std::vector<uint32_t>& producersOf(uint32_t resIdx) const;
    const std::vector<uint32_t>& consumersOf(uint32_t resIdx) const;
    const std::vector<uint32_t>& extractorsOf(uint32_t resIdx) const;
    const std::vector<uint32_t>& disposalRecipes() const { return m_disposalRecipes; }
    const std::vector<uint32_t>& disposalRecipesFor(uint32_t resIdx) const;
    const std::vector<uint32_t>& naturalRawResources() const { return m_naturalRawResources; }

    double kindUnitScale(std::string_view kindId) const;
    double resourceUnitScale(uint32_t resIdx) const;

    const std::vector<LinearMetricInfo>& linearMetrics() const { return m_linearMetrics; }
    bool isLinearMetric(std::string_view metricId) const;
    std::optional<std::string> primaryPowerMetricId() const;

    const gamedata::EntityVisibility& entityVisibility() const { return m_visibility; }

private:
    friend class ProductionGenerator;
    friend struct generator_detail::GenerateContext;

    struct ExtraPortIncidence {
        uint32_t res_idx = 0;
        uint32_t machine_idx = 0;
        bool is_input = true;
        bool from_default_eval = true;
        double amount_per_craft = 0.0;
    };

    struct RecipeParamInputGroup {
        std::vector<uint32_t> candidate_res_indices;
        bool allow_none = false;
    };

    bool m_cancelled = false;
    bool m_packHasExtractors = false;
    uint64_t m_globalsRevision = 0;
    size_t m_resourceCount = 0;
    size_t m_recipeCount = 0;
    double m_buildTimeMs = 0.0;

    gamedata::EntityVisibility m_visibility;

    gamedata::StringHashMap<uint32_t> m_resourceIdToIdx;
    std::vector<uint8_t> m_isNaturalRaw;
    std::vector<uint8_t> m_isExplicitRaw;
    std::vector<uint8_t> m_isRateInvariantRes;
    std::vector<uint32_t> m_naturalRawResources;

    struct StaticPortAmt {
        uint32_t res_idx = 0;
        double amount = 0.0;
    };

    std::vector<uint8_t> m_isExtractorRecipe;
    std::vector<uint8_t> m_isStrictWorldExtractor; // Any in=[] recipe with non-energy output (incl. extra_port farms/drills)
    std::vector<std::vector<uint32_t>> m_extractorMachines; // Machines on extractor rIdx with 0 active non-energy extra_in
    std::vector<std::vector<uint32_t>> m_recipeCompatibleMachineIndices; // Resolved machine indices matching compatible_machine_ids
    std::vector<std::vector<uint32_t>> m_extraPortMachineRecipes;        // Per machine with extra_ports, compatible recipe indices
    std::vector<uint8_t> m_isDisposalRecipe;
    std::vector<uint32_t> m_disposalRecipes;
    std::vector<std::vector<uint32_t>> m_disposalByRes;

    // Flat CSR expected static port amounts (amount * chance, summed per resIdx per recipe)
    std::vector<uint32_t> m_staticInOffset;
    std::vector<StaticPortAmt> m_staticInEntries;
    std::vector<uint32_t> m_staticOutOffset;
    std::vector<StaticPortAmt> m_staticOutEntries;

    // Resource -> deduplicated sorted recipe indices
    std::vector<std::vector<uint32_t>> m_producersOf;
    std::vector<std::vector<uint32_t>> m_consumersOf;
    std::vector<std::vector<uint32_t>> m_extractorsOf;

    // Per-recipe static incidence for O(1) cone expansion and co-inductive dead-end pruning
    std::vector<std::vector<uint32_t>> m_recipeStaticInputs;         // All static input resources (fixed + param candidates)
    std::vector<std::vector<uint32_t>> m_recipeMandatoryInputs;      // Unconditionally enabled fixed static inputs
    std::vector<std::vector<uint32_t>> m_recipeStaticOutputs;        // All static output resources (fixed + param candidates)
    std::vector<std::vector<uint32_t>> m_recipeNetStaticOutputs;     // Static outputs with net positive production (outAmt > uncondIn)
    std::vector<std::vector<uint32_t>> m_recipeNetSelfLoopResources; // Resources where static a_out >= a_in > 0 on this recipe
    std::vector<std::vector<uint32_t>> m_recipeNetPositiveSelfLoopResources; // Resources where static a_out > a_in > 0 (matter duplication / Kovarex)
    std::vector<std::vector<RecipeParamInputGroup>> m_recipeParamInputGroups;
    std::vector<uint8_t> m_recipeHasResourceParam;                   // 1 if any static in/out port uses resource_param

    // Per-recipe extra-port incidence (from default batch eval + extra_port resource_param candidates)
    std::vector<std::vector<ExtraPortIncidence>> m_recipeExtraPorts;
    std::vector<uint8_t> m_recipeHasAnyExtraInput;
    std::vector<uint8_t> m_recipeHasAnyExtraOutput;

    // Resource-kind median positive port amount scaling
    std::unordered_map<std::string, double> m_kindUnitScale;
    std::vector<double> m_resourceUnitScale;

    // Linear metrics discovered across profiles & recipe overrides
    std::vector<LinearMetricInfo> m_linearMetrics;
    std::unordered_set<std::string> m_linearMetricIds;
};

// ============================================================================
// Production Generator Engine (§2.2–§2.5, §2.7)
// ============================================================================

class ProductionGenerator {
public:
    static constexpr size_t kMaxResourceChoiceVariants = 8;
    static constexpr size_t kMaxAutoEnumOptionsPerParam = 16;
    static constexpr size_t kMaxAutoEnumVariantsPerMachine = 16;

    static GeneratorResult generate(
        std::shared_ptr<const gamedata::GamePackage> pkg,
        const GeneratorRequest& req,
        const CatalogIncidenceIndex& index,
        const gamedata::ResolvedGlobals& globals,
        const std::vector<std::string>& preferredMachines = {},
        const std::unordered_map<std::string, gamedata::ParamValue>* storedGlobals = nullptr,
        const std::atomic<bool>* cancelFlag = nullptr);

    // Convenience overload that builds a transient CatalogIncidenceIndex on the fly.
    static GeneratorResult generate(
        std::shared_ptr<const gamedata::GamePackage> pkg,
        const GeneratorRequest& req,
        const gamedata::ResolvedGlobals& globals,
        const std::vector<std::string>& preferredMachines = {},
        const std::unordered_map<std::string, gamedata::ParamValue>* storedGlobals = nullptr,
        const std::atomic<bool>* cancelFlag = nullptr);
};

// ============================================================================
// Headless Blacklist, Fix-Action & Free-Placement Helpers (§2.4, §2.6)
// ============================================================================

// Returns true iff `req` has valid targets and anchors:
// - at least one target, every Fixed target has a finite positive rate, and
// - either at least one Fixed target OR at least one enabled finite-capped (> 0) input.
bool hasValidGeneratorTargetsAndAnchors(const GeneratorRequest& req);

// Inserts (or bumps to most-recent) a blacklist entry and synchronizes ResourceInput entries
// with `req.inputs` (setting enabled = false). Returns true if newly added or updated.
bool addBlacklistEntry(
    GeneratorRequest& req,
    GeneratorBlacklistKind kind,
    const std::string& id,
    const std::string& displayName = {});

// Removes a blacklist entry and, for ResourceInput, re-enables the corresponding input spec.
bool removeBlacklistEntry(
    GeneratorRequest& req,
    GeneratorBlacklistKind kind,
    const std::string& id);

// Removes the most recently added blacklist entry (highest seq) and returns it if present.
std::optional<GeneratorBlacklistEntry> undoLastBlacklistEntry(GeneratorRequest& req);

// Clears all blacklist entries and re-enables all 0-disabled inputs.
void clearBlacklist(GeneratorRequest& req);

// Returns a copy of `req.blacklist` sorted in reverse chronological order (highest seq first).
std::vector<GeneratorBlacklistEntry> orderedBlacklistNewestFirst(const GeneratorRequest& req);

// Applies a 1-click infeasibility repair action directly to `req`.
bool applyGeneratorFixAction(
    GeneratorRequest& req,
    const GeneratorFixAction& fix,
    const gamedata::GamePackage& pkg);

// Returns true iff `pdef` is an Enum parameter that automatically expands under
// `GeneratorRequest::auto_expand_tier_enums` (no fixed pack default, dynamic `allowed_if`,
// and either matches a pack progression-tier global scale or uses a numeric `t`/`tier`
// progression option set).
bool isPackAutoTierEnumParam(
    const gamedata::GamePackage& pkg,
    const gamedata::ParameterDef& pdef,
    const gamedata::ResolvedGlobals& globals);

// Computes a clean, non-overlapping top-left anchor on `targetSubgraphId` for placing a
// generated graph (or wrapped Subgraph Card) beside existing items.
Vec2 computeFreePlacementAnchor(
    const FactoryGraph& targetGraph,
    uint64_t targetSubgraphId,
    const Rect& previewBounds,
    NodeDensity density = NodeDensity::Default,
    float gapX = 96.0f);

#endif // PRODUCTIONGENERATOR_H

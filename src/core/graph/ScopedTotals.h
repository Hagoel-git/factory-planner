#ifndef SCOPEDTOTALS_H
#define SCOPEDTOTALS_H

#include "core/data/GameDataV4.h"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

class FactoryGraph;
class FactorySolver;

enum class TotalsScope {
    Project,
    Subgraph, // Scoped strictly to subgraphNodeIds (empty span -> 0 nodes)
    Selection
};

struct ResourceBalanceRow {
    std::string resource_key;
    std::string display_name;
    std::string resource_kind;
    double rate_per_s = 0.0; // Canonical rate per second
    std::vector<uint64_t> contributing_node_ids;
};

struct ResourceBalanceResult {
    std::vector<ResourceBalanceRow> inputs;
    std::vector<ResourceBalanceRow> outputs;
    std::vector<ResourceBalanceRow> excess;
};

struct GroupBreakdownRow {
    std::string bucket_key; // Unique deterministic key for hover tooltip caching
    std::string label;
    std::string badge_text;
    std::string badge_color; // "#RRGGBB" or empty
    std::string badge_option_set;
    std::string badge_option_key;

    gamedata::GroupRowIconMode icon_mode = gamedata::GroupRowIconMode::NodeIcon;
    std::string machine_key;       // Used for NodeIcon / Machine modes
    std::string variant_icon_id;   // "<machine>_<opt>" when icon_param active, else empty
    std::string icon_option_set;   // Used for Param (enum) icon mode
    std::string icon_option_key;   // Used for Param (enum) icon mode
    std::string icon_resource_key; // Used for Param (resource_choice) icon mode

    double exact_machines = 0.0;
    double rounded_machines = 0.0;

    bool has_inline_metric = false;
    gamedata::MetricTotal inline_metric;

    std::vector<uint64_t> node_ids;
};

struct GroupBreakdownNodeEntry {
    uint64_t node_id = 0;
    std::string display_name;
    double machine_count = 0.0;
};

struct GroupBreakdownParamSummary {
    std::string param_id;
    std::string label;
    std::string value;
};

struct GroupBreakdownTooltipData {
    std::string bucket_key;
    std::vector<gamedata::MetricTotal> metrics;
    std::vector<GroupBreakdownParamSummary> params;
    std::vector<GroupBreakdownNodeEntry> top_nodes;
    size_t total_node_count = 0;
    size_t overflow_node_count = 0;
};

struct NodeListMetricCell {
    std::string column_id; // "machine_count", metric ID, or "param.<id>"
    bool has_value = false;
    double value = 0.0;
    bool is_error = false;
    bool is_param = false;
    std::string display_text; // Formatted value for param.<id> columns
    std::string badge_color;  // Optional "#RRGGBB" for enum param badges
    std::string option_set;   // Optional enum option_set for icon lookup
    std::string option_key;   // Optional enum option_key for icon lookup
};

struct NodeListRow {
    uint64_t node_id = 0;
    std::string display_name;
    std::string machine_key;
    std::string machine_name;
    std::string variant_icon_id;
    double machine_count = 0.0;
    std::vector<NodeListMetricCell> cells;
};

struct EvaluatedPanelSection {
    gamedata::PanelBlockKind kind = gamedata::PanelBlockKind::MetricsSummary;
    std::string title;
    bool default_open = true;
    bool visible = true;

    // MetricsSummary
    std::vector<gamedata::MetricTotal> metrics;

    // ResourceBalance
    ResourceBalanceResult balance;

    // GroupBreakdown
    std::vector<GroupBreakdownRow> groups;

    // GlobalsGroup
    bool has_explicit_globals = false;
    std::vector<std::string> globals;

    // NodeList
    std::vector<std::string> node_list_columns;
    std::vector<NodeListRow> nodes;
};

struct ScopedTotalsResult {
    TotalsScope scope = TotalsScope::Project;
    size_t scoped_node_count = 0; // Active (non-muted, resolved) nodes in scope
    std::vector<EvaluatedPanelSection> sections;
};

// Returns pack-declared `totals_sections` when present, or the built-in 3-section default
// (`metrics_summary`, `resource_balance`, `group_breakdown` by `machine.id`).
std::vector<gamedata::PanelSectionDef> resolveTotalsSections(const gamedata::GamePackage& pkg);

// Pure headless scoped aggregation engine (`REV-3`, `ADD-3 §5`, §7.4).
// Computes Metrics Summary, Resource I/O Balance, Group Breakdown, Globals Group metadata,
// and Node Lists over the active (non-muted, resolved) nodes in the requested scope.
ScopedTotalsResult computeScopedTotals(
    const FactoryGraph& graph,
    const FactorySolver& solver,
    TotalsScope scope,
    std::span<const uint64_t> selectedNodeIds,
    std::span<const gamedata::PanelSectionDef> sections,
    std::span<const uint64_t> subgraphNodeIds = {});

// Convenience overload that evaluates `resolveTotalsSections(graph.getGameData())`.
ScopedTotalsResult computeScopedTotals(
    const FactoryGraph& graph,
    const FactorySolver& solver,
    TotalsScope scope,
    std::span<const uint64_t> selectedNodeIds = {},
    std::span<const uint64_t> subgraphNodeIds = {});

// Computes the lazy/cached rich hover summary for one `group_breakdown` bucket:
// aggregated group metrics via `aggregateMetricTotals()`, shared parameter summary,
// and up to `maxListedNodes` (default 10) contributing nodes + overflow count.
GroupBreakdownTooltipData computeGroupBreakdownTooltip(
    const FactoryGraph& graph,
    const FactorySolver& solver,
    const gamedata::PanelSectionDef& sectionDef,
    const GroupBreakdownRow& row,
    size_t maxListedNodes = 10);

// Stable pack custom panel key ("<game_id>:<panel_id>") for visibility persistence.
std::string formatPackPanelKey(std::string_view gameId, std::string_view panelId);

// Stable ImGui window ID ("<Title>###pack_panel:<game_id>:<panel_id>") so switching packs
// or renaming panel titles never breaks `imgui.ini` docking state (REV-1, Task 6.7).
std::string formatPackPanelWindowName(
    std::string_view gameId,
    const gamedata::CustomPanelDef& panel);

#endif // SCOPEDTOTALS_H

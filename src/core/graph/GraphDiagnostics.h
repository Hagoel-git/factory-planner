#ifndef GRAPHDIAGNOSTICS_H
#define GRAPHDIAGNOSTICS_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "core/graph/FactorySolver.h"
#include "core/graph/Node.h"
#include "core/graph/Subgraph.h"

class FactoryGraph;

enum class ProblemSeverity {
    Error,
    Warning,
    Bottleneck
};

enum class ProblemTargetKind {
    Node,
    Port,
    Connection,
    ProjectGlobal
};

struct GraphProblem {
    ProblemSeverity severity = ProblemSeverity::Error;
    ProblemTargetKind target_kind = ProblemTargetKind::Node;
    std::string tag;      // "ERROR", "UNRESOLVED", "BLOCKED", "WARNING", "INVALID FORMULA", "INVALID WIRE", "BOTTLENECK"
    uint64_t node_id = static_cast<uint64_t>(-1);
    uint64_t port_id = static_cast<uint64_t>(-1);
    uint64_t connection_id = static_cast<uint64_t>(-1);
    uint64_t subgraph_id = kRootSubgraphId;
    std::string subgraph_path; // Empty for Root or ProjectGlobal; e.g. "Petrochem / Polyethylene"
    std::string field_id; // Global ID or parameter ID when applicable
    std::string subject;  // Human-readable target name (node name, global label, wire description)
    std::string message;
    double saturation = -1.0; // [0, 1] for Bottleneck problems; -1 otherwise
    std::vector<FactorySolver::BottleneckCause> causes; // Non-empty for Bottleneck problems
};

struct ProblemCounts {
    size_t errors = 0;
    size_t warnings = 0;
    size_t bottlenecks = 0;

    size_t total() const { return errors + warnings + bottlenecks; }
};

enum class ExplorerNodeHealth {
    Ok,
    Warning,
    Bottleneck,
    Error,
    Muted
};

struct ExplorerNodeEntry {
    uint64_t node_id = 0;
    uint64_t subgraph_id = kRootSubgraphId;
    NodeKind kind = NodeKind::Recipe;
    std::string virtual_resource_key;
    std::string display_name;
    std::string machine_name;
    std::string machine_key;
    std::string variant_icon_id;
    double machine_count = 0.0;
    ExplorerNodeHealth health = ExplorerNodeHealth::Ok;
    bool muted = false;
};

enum class ExplorerFirstMatchKind {
    None,
    Node,
    Subgraph
};

struct ExplorerSubgraphNode {
    uint64_t subgraph_id = kRootSubgraphId; // 0 = Root
    uint64_t parent_id = kRootSubgraphId;
    std::string name;                       // "Root" for 0, else Subgraph::name
    std::string accent_color;
    SubgraphIconSpec icon;
    bool effectively_muted = false;
    ExplorerNodeHealth health = ExplorerNodeHealth::Ok;

    size_t total_node_count = 0;            // Recursive total nodes in this branch
    size_t matched_node_count = 0;          // Recursive matched nodes in this branch
    bool direct_matches_query = false;      // Subgraph's own name/path matched all query tokens
    bool has_matching_descendant = false;   // Any descendant node or subgraph matched

    std::vector<ExplorerSubgraphNode> child_subgraphs;
    std::vector<ExplorerNodeEntry> direct_nodes;
};

struct ExplorerTree {
    ExplorerSubgraphNode root;
    bool query_active = false;
    size_t total_matched_nodes = 0;
    size_t total_matched_subgraphs = 0;
    ExplorerFirstMatchKind first_match_kind = ExplorerFirstMatchKind::None;
    uint64_t first_match_id = 0;
};

// Formats solver bottleneck causes into a concise human-readable attribution string
// such as "Limited by Mine Iron (Iron Ore)" or "Limited by Smelter (Machines)".
std::string formatBottleneckCausesSummary(
    const FactoryGraph& graph,
    const std::vector<FactorySolver::BottleneckCause>& causes,
    size_t maxListed = 3);

// Pure headless diagnostic collector (`ADD-2`, §7.4).
// Aggregates invalid formulas, global diagnostics, unresolved/blocked/error/warning nodes,
// post-solve metric errors, invalid wires, and bottlenecked port/node goals in deterministic order.
// Muted nodes are excluded per `ADD-5`.
std::vector<GraphProblem> collectProblems(const FactoryGraph& graph, const FactorySolver& solver);

ProblemCounts countProblems(const std::vector<GraphProblem>& problems);

// Resolves dynamic `icon_param` machine icon ID ("<machine_id>_<opt_key>") when applicable,
// or empty string if the machine has no active `icon_param` option.
std::string resolveNodeMachineVariantIconId(const FactoryGraph& graph, const Node& node);

// Pure headless Graph Explorer row builder & multi-token filter (`ADD-2`).
// Matches whitespace-separated tokens (case-insensitive AND) against node name, subgraph path,
// recipe name/id, machine name/id, and port resource names/ids.
std::vector<ExplorerNodeEntry> filterExplorerNodes(
    const FactoryGraph& graph,
    const FactorySolver& solver,
    std::string_view query);

// Pure headless hierarchical Graph Explorer tree builder (Subgraphs spec §8.3).
// Organizes subgraphs and nodes recursively under Root, computes rolled-up subgraph health
// and counts, prunes non-matching branches when a query is active, and records the first match.
ExplorerTree buildExplorerTree(
    const FactoryGraph& graph,
    const FactorySolver& solver,
    std::string_view query);

#endif // GRAPHDIAGNOSTICS_H

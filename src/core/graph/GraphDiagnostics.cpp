#include "core/graph/GraphDiagnostics.h"

#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"
#include "common/StringUtils.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <functional>
#include <unordered_map>
#include <unordered_set>

namespace {

std::string toLowerAscii(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

std::vector<std::string> splitLowerTokens(std::string_view query) {
    std::vector<std::string> tokens;
    size_t i = 0;
    while (i < query.size()) {
        while (i < query.size() && std::isspace(static_cast<unsigned char>(query[i]))) {
            ++i;
        }
        const size_t start = i;
        while (i < query.size() && !std::isspace(static_cast<unsigned char>(query[i]))) {
            ++i;
        }
        if (i > start) {
            tokens.push_back(toLowerAscii(query.substr(start, i - start)));
        }
    }
    return tokens;
}

std::string resourceDisplayName(const GameData& gameData, const std::string& resourceKey) {
    if (const Resource* res = gameData.findResource(resourceKey)) {
        if (!res->name.empty()) {
            return res->name;
        }
    }
    return resourceKey;
}

std::string formatPercent(double ratio) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f%%", std::clamp(ratio, 0.0, 1.0) * 100.0);
    return buf;
}

int severityRank(ProblemSeverity sev) {
    switch (sev) {
        case ProblemSeverity::Error:      return 0;
        case ProblemSeverity::Warning:    return 1;
        case ProblemSeverity::Bottleneck: return 2;
    }
    return 3;
}

int targetKindRank(ProblemTargetKind kind) {
    switch (kind) {
        case ProblemTargetKind::ProjectGlobal: return 0;
        case ProblemTargetKind::Node:          return 1;
        case ProblemTargetKind::Port:          return 2;
        case ProblemTargetKind::Connection:    return 3;
    }
    return 4;
}

} // namespace

std::string formatBottleneckCausesSummary(
    const FactoryGraph& graph,
    const std::vector<FactorySolver::BottleneckCause>& causes,
    size_t maxListed) {
    if (causes.empty()) {
        return {};
    }
    const GameData& gameData = graph.getGameData();
    std::vector<std::string> parts;
    parts.reserve(std::min(causes.size(), maxListed));
    for (const auto& c : causes) {
        if (parts.size() >= maxListed) {
            break;
        }
        const Node* n = (c.node_id != static_cast<uint64_t>(-1)) ? graph.getNode(c.node_id) : nullptr;
        const std::string nodeLabel = (n && !n->name.empty())
            ? n->name
            : ("Node #" + std::to_string(c.node_id));
        switch (c.kind) {
            case FactorySolver::BottleneckCauseKind::PortCap: {
                const Port* p = (c.port_id != static_cast<uint64_t>(-1)) ? graph.getPort(c.port_id) : nullptr;
                const std::string resName = (p && !p->resource_key.empty())
                    ? resourceDisplayName(gameData, p->resource_key)
                    : (p ? p->slot_key : "Port");
                parts.push_back(nodeLabel + " (" + resName + ")");
                break;
            }
            case FactorySolver::BottleneckCauseKind::MachineCap: {
                parts.push_back(nodeLabel + " (Machines)");
                break;
            }
            case FactorySolver::BottleneckCauseKind::NoOverflow: {
                const Port* p = (c.port_id != static_cast<uint64_t>(-1)) ? graph.getPort(c.port_id) : nullptr;
                const std::string resName = (p && !p->resource_key.empty())
                    ? resourceDisplayName(gameData, p->resource_key)
                    : (p ? p->slot_key : "Output");
                parts.push_back("no-overflow on " + nodeLabel + " (" + resName + ")");
                break;
            }
            case FactorySolver::BottleneckCauseKind::ClosedCycleStarvation: {
                parts.push_back("closed cycle (no external supply)");
                break;
            }
        }
    }
    if (parts.empty()) {
        return {};
    }
    std::string out = "Limited by ";
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out += ", ";
        out += parts[i];
    }
    if (causes.size() > parts.size()) {
        out += " (+" + std::to_string(causes.size() - parts.size()) + " more)";
    }
    return out;
}

std::string resolveNodeMachineVariantIconId(const FactoryGraph& graph, const Node& node) {
    if (node.is_unresolved || node.machine_key.empty()) {
        return {};
    }
    const GameData& gameData = graph.getGameData();
    const Machine* mach = gameData.findMachine(node.machine_key);
    if (!mach) {
        return {};
    }
    const std::optional<std::string> iconParam = gameData.effectiveMachineIconParam(*mach);
    if (!iconParam.has_value() || iconParam->empty()) {
        return {};
    }

    std::string optKey;
    if (const gamedata::NodeEval* eval = graph.getNodeEval(node.id)) {
        if (auto it = eval->resolved_params.find(*iconParam);
            it != eval->resolved_params.end() && it->second.isString()) {
            optKey = it->second.asString();
        }
    }
    if (optKey.empty()) {
        if (auto it = node.params.find(*iconParam);
            it != node.params.end() && it->second.isString()) {
            optKey = it->second.asString();
        }
    }
    if (optKey.empty()) {
        if (const gamedata::ParameterDef* pdef = gameData.findParameter(*iconParam)) {
            if (pdef->default_value.isString()) {
                optKey = pdef->default_value.asString();
            }
        }
    }
    if (optKey.empty()) {
        return {};
    }
    return mach->id + "_" + optKey;
}

std::vector<GraphProblem> collectProblems(const FactoryGraph& graph, const FactorySolver& solver) {
    std::vector<GraphProblem> problems;
    const GameData& gameData = graph.getGameData();

    std::unordered_map<uint64_t, std::string> subgraphPathCache;
    auto assignSubgraphContext = [&](GraphProblem& gp, const Node* n) {
        if (!n || n->subgraph_id == kRootSubgraphId) {
            return;
        }
        gp.subgraph_id = n->subgraph_id;
        auto it = subgraphPathCache.find(n->subgraph_id);
        if (it == subgraphPathCache.end()) {
            it = subgraphPathCache.emplace(
                n->subgraph_id, graph.formatSubgraphPath(n->subgraph_id)).first;
        }
        gp.subgraph_path = it->second;
    };

    // 1. Invalid formulas (globals, node machine constraints, node params, port constraints).
    // Muted nodes are excluded from Problems per ADD-5.
    const std::vector<FormulaProblem> formulaProblems = graph.collectFormulaProblems();
    for (const FormulaProblem& fp : formulaProblems) {
        if (fp.kind != FormulaProblem::TargetKind::ProjectGlobal) {
            const Node* n = graph.getNode(fp.node_id);
            if (!n || graph.isNodeEffectivelyMuted(n->id)) {
                continue;
            }
        }
        GraphProblem gp;
        gp.severity = ProblemSeverity::Error;
        gp.tag = "INVALID FORMULA";
        gp.node_id = fp.node_id;
        gp.port_id = fp.port_id;
        gp.field_id = fp.field_id;
        gp.message = fp.message;
        switch (fp.kind) {
            case FormulaProblem::TargetKind::ProjectGlobal: {
                gp.target_kind = ProblemTargetKind::ProjectGlobal;
                const gamedata::ParameterDef* gdef = gameData.findGlobal(fp.field_id);
                gp.subject = (gdef && !gdef->label.empty()) ? gdef->label : fp.field_id;
                break;
            }
            case FormulaProblem::TargetKind::NodeMachineConstraint: {
                gp.target_kind = ProblemTargetKind::Node;
                const Node* n = graph.getNode(fp.node_id);
                gp.subject = n ? n->name : ("Node #" + std::to_string(fp.node_id));
                assignSubgraphContext(gp, n);
                break;
            }
            case FormulaProblem::TargetKind::NodeParam: {
                gp.target_kind = ProblemTargetKind::Node;
                const Node* n = graph.getNode(fp.node_id);
                gp.subject = n ? n->name : ("Node #" + std::to_string(fp.node_id));
                assignSubgraphContext(gp, n);
                break;
            }
            case FormulaProblem::TargetKind::PortConstraint: {
                gp.target_kind = ProblemTargetKind::Port;
                const Node* n = graph.getNode(fp.node_id);
                const Port* p = graph.getPort(fp.port_id);
                std::string subj = n ? n->name : ("Node #" + std::to_string(fp.node_id));
                if (p && !p->resource_key.empty()) {
                    subj += " (" + resourceDisplayName(gameData, p->resource_key) + ")";
                }
                gp.subject = std::move(subj);
                assignSubgraphContext(gp, n);
                break;
            }
        }
        problems.push_back(std::move(gp));
    }

    // 2. Project Global evaluation diagnostics.
    {
        const gamedata::ResolvedGlobals& resolvedGlobals = graph.getResolvedGlobals();
        for (const gamedata::ParameterDef& gdef : gameData.globals) {
            const std::string gLabel = gdef.label.empty() ? gdef.id : gdef.label;
            const auto msgIt = resolvedGlobals.messages_by_global.find(gdef.id);
            bool emittedFromMessages = false;
            if (msgIt != resolvedGlobals.messages_by_global.end()) {
                for (const gamedata::EvalMessage& msg : msgIt->second) {
                    if (msg.severity == gamedata::EvalStatus::OK) {
                        continue;
                    }
                    emittedFromMessages = true;
                    GraphProblem gp;
                    gp.target_kind = ProblemTargetKind::ProjectGlobal;
                    gp.field_id = gdef.id;
                    gp.subject = gLabel;
                    gp.message = msg.text;
                    if (msg.severity == gamedata::EvalStatus::WARNING) {
                        gp.severity = ProblemSeverity::Warning;
                        gp.tag = "WARNING";
                    } else if (msg.severity == gamedata::EvalStatus::BLOCKED) {
                        gp.severity = ProblemSeverity::Error;
                        gp.tag = "BLOCKED";
                    } else {
                        gp.severity = ProblemSeverity::Error;
                        gp.tag = "ERROR";
                    }
                    problems.push_back(std::move(gp));
                }
            }
            if (!emittedFromMessages) {
                const auto stIt = resolvedGlobals.status_by_global.find(gdef.id);
                if (stIt != resolvedGlobals.status_by_global.end() &&
                    stIt->second != gamedata::EvalStatus::OK) {
                    GraphProblem gp;
                    gp.target_kind = ProblemTargetKind::ProjectGlobal;
                    gp.field_id = gdef.id;
                    gp.subject = gLabel;
                    if (stIt->second == gamedata::EvalStatus::WARNING) {
                        gp.severity = ProblemSeverity::Warning;
                        gp.tag = "WARNING";
                        gp.message = "Global '" + gLabel + "' has a warning.";
                    } else if (stIt->second == gamedata::EvalStatus::BLOCKED) {
                        gp.severity = ProblemSeverity::Error;
                        gp.tag = "BLOCKED";
                        gp.message = "Global '" + gLabel + "' is blocked.";
                    } else {
                        gp.severity = ProblemSeverity::Error;
                        gp.tag = "ERROR";
                        gp.message = "Global '" + gLabel + "' failed evaluation.";
                    }
                    problems.push_back(std::move(gp));
                }
            }
        }
    }

    // 3. Nodes sorted deterministically by ID (skip muted nodes per ADD-5).
    std::vector<const Node*> sortedNodes;
    sortedNodes.reserve(graph.getNodes().size());
    for (const Node& n : graph.getNodes()) {
        sortedNodes.push_back(&n);
    }
    std::sort(sortedNodes.begin(), sortedNodes.end(),
              [](const Node* a, const Node* b) { return a->id < b->id; });

    for (const Node* node : sortedNodes) {
        if (!node || graph.isNodeEffectivelyMuted(node->id)) {
            continue;
        }
        const std::string nodeLabel = node->name.empty()
            ? ("Node #" + std::to_string(node->id))
            : node->name;

        if (node->is_unresolved) {
            GraphProblem gp;
            gp.severity = ProblemSeverity::Error;
            gp.target_kind = ProblemTargetKind::Node;
            gp.tag = "UNRESOLVED";
            gp.node_id = node->id;
            gp.subject = nodeLabel;
            assignSubgraphContext(gp, node);
            if (node->isVirtualTerminal()) {
                gp.message = "Unresolved resource '" + node->virtual_resource_key +
                             "' on virtual terminal not found in active game pack.";
            } else {
                gp.message = "Unresolved recipe '" + node->selected_recipe_key + "' or machine '" +
                             node->machine_key + "' not found in active game pack.";
            }
            problems.push_back(std::move(gp));
            continue;
        }

        const gamedata::NodeEval* nodeEval = graph.getNodeEval(node->id);
        if (nodeEval) {
            bool emittedMsg = false;
            for (const gamedata::EvalMessage& msg : nodeEval->messages) {
                if (msg.severity == gamedata::EvalStatus::OK) {
                    continue;
                }
                emittedMsg = true;
                GraphProblem gp;
                gp.target_kind = ProblemTargetKind::Node;
                gp.node_id = node->id;
                gp.subject = nodeLabel;
                gp.message = msg.text;
                assignSubgraphContext(gp, node);
                if (msg.severity == gamedata::EvalStatus::WARNING) {
                    gp.severity = ProblemSeverity::Warning;
                    gp.tag = "WARNING";
                } else if (msg.severity == gamedata::EvalStatus::BLOCKED) {
                    gp.severity = ProblemSeverity::Error;
                    gp.tag = "BLOCKED";
                } else {
                    gp.severity = ProblemSeverity::Error;
                    gp.tag = "ERROR";
                }
                problems.push_back(std::move(gp));
            }
            if (!emittedMsg && nodeEval->status != gamedata::EvalStatus::OK) {
                GraphProblem gp;
                gp.target_kind = ProblemTargetKind::Node;
                gp.node_id = node->id;
                gp.subject = nodeLabel;
                assignSubgraphContext(gp, node);
                if (nodeEval->status == gamedata::EvalStatus::WARNING) {
                    gp.severity = ProblemSeverity::Warning;
                    gp.tag = "WARNING";
                    gp.message = "Node evaluation warning.";
                } else if (nodeEval->status == gamedata::EvalStatus::BLOCKED) {
                    gp.severity = ProblemSeverity::Error;
                    gp.tag = "BLOCKED";
                    gp.message = "Node is blocked by a requirement rule.";
                } else {
                    gp.severity = ProblemSeverity::Error;
                    gp.tag = "ERROR";
                    gp.message = "Node failed pre-solve evaluation.";
                }
                problems.push_back(std::move(gp));
            }
        }

        // Post-solve metric runtime errors
        if (const gamedata::NodeMetricsResult* metrics = solver.getNodeMetrics(node->id)) {
            std::unordered_set<std::string> reportedMetricMessages;
            for (const gamedata::MetricDef& mdef : gameData.metrics) {
                const auto* nm = metrics->findMetric(mdef.id);
                if (!nm || !nm->enabled || nm->status != gamedata::EvalStatus::ERROR) {
                    continue;
                }
                GraphProblem gp;
                gp.severity = ProblemSeverity::Error;
                gp.target_kind = ProblemTargetKind::Node;
                gp.tag = "ERROR";
                gp.node_id = node->id;
                gp.field_id = mdef.id;
                gp.subject = nodeLabel;
                assignSubgraphContext(gp, node);
                const std::string mLabel = mdef.label.empty() ? mdef.id : mdef.label;
                gp.message = "Metric '" + mLabel + "' error" +
                             (nm->error_message.empty() ? "" : (": " + nm->error_message));
                if (!nm->error_message.empty()) {
                    reportedMetricMessages.insert(nm->error_message);
                }
                problems.push_back(std::move(gp));
            }
            for (const gamedata::EvalMessage& msg : metrics->messages) {
                if (msg.severity == gamedata::EvalStatus::OK) {
                    continue;
                }
                if (reportedMetricMessages.contains(msg.text)) {
                    continue;
                }
                GraphProblem gp;
                gp.target_kind = ProblemTargetKind::Node;
                gp.node_id = node->id;
                gp.subject = nodeLabel;
                gp.message = msg.text;
                assignSubgraphContext(gp, node);
                if (msg.severity == gamedata::EvalStatus::WARNING) {
                    gp.severity = ProblemSeverity::Warning;
                    gp.tag = "WARNING";
                } else {
                    gp.severity = ProblemSeverity::Error;
                    gp.tag = "ERROR";
                }
                problems.push_back(std::move(gp));
            }
        }

        // Node machine-count goal bottleneck
        if (solver.isNodeGoalBottlenecked(node->id)) {
            const double sat = solver.getNodeGoalSaturation(node->id);
            GraphProblem gp;
            gp.severity = ProblemSeverity::Bottleneck;
            gp.target_kind = ProblemTargetKind::Node;
            gp.tag = "BOTTLENECK";
            gp.node_id = node->id;
            gp.subject = nodeLabel;
            assignSubgraphContext(gp, node);
            gp.saturation = sat;
            gp.causes = solver.getNodeBottleneckCauses(node->id);
            gp.message = "Machine count goal saturated at " + formatPercent(sat);
            const std::string causeStr = formatBottleneckCausesSummary(graph, gp.causes);
            if (!causeStr.empty()) {
                gp.message += " — " + causeStr;
            }
            gp.message += ".";
            problems.push_back(std::move(gp));
        }

        // Ports: unresolved slots & bottlenecked port goals
        auto checkPorts = [&](const std::vector<uint64_t>& portIds) {
            for (uint64_t pid : portIds) {
                const Port* port = graph.getPort(pid);
                if (!port) continue;
                const std::string resName = resourceDisplayName(gameData, port->resource_key);
                if (port->is_unresolved) {
                    GraphProblem gp;
                    gp.severity = ProblemSeverity::Warning;
                    gp.target_kind = ProblemTargetKind::Port;
                    gp.tag = "UNRESOLVED";
                    gp.node_id = node->id;
                    gp.port_id = port->id;
                    gp.subject = nodeLabel + " (" + resName + ")";
                    assignSubgraphContext(gp, node);
                    gp.message = "Unresolved port slot '" + port->slot_key + "' no longer matches recipe/profile.";
                    problems.push_back(std::move(gp));
                }
                if (solver.isGoalBottlenecked(port->id)) {
                    const double sat = solver.getGoalSaturation(port->id);
                    GraphProblem gp;
                    gp.severity = ProblemSeverity::Bottleneck;
                    gp.target_kind = ProblemTargetKind::Port;
                    gp.tag = "BOTTLENECK";
                    gp.node_id = node->id;
                    gp.port_id = port->id;
                    gp.subject = nodeLabel + " (" + resName + ")";
                    assignSubgraphContext(gp, node);
                    gp.saturation = sat;
                    gp.causes = solver.getPortBottleneckCauses(port->id);
                    gp.message = "Goal on " + resName + " saturated at " + formatPercent(sat);
                    const std::string causeStr = formatBottleneckCausesSummary(graph, gp.causes);
                    if (!causeStr.empty()) {
                        gp.message += " — " + causeStr;
                    }
                    gp.message += ".";
                    problems.push_back(std::move(gp));
                }
            }
        };
        checkPorts(node->input_ports);
        checkPorts(node->output_ports);
    }

    // 4. Invalid wires (sorted by connection ID; INACTIVE wires on muted/blocked nodes are ignored).
    std::vector<const Connection*> sortedConns;
    sortedConns.reserve(graph.getConnections().size());
    for (const Connection& c : graph.getConnections()) {
        if (c.state == WireState::INVALID) {
            sortedConns.push_back(&c);
        }
    }
    std::sort(sortedConns.begin(), sortedConns.end(),
              [](const Connection* a, const Connection* b) { return a->id < b->id; });

    for (const Connection* conn : sortedConns) {
        const Port* fromPort = graph.getPort(conn->from_port);
        const Port* toPort = graph.getPort(conn->to_port);
        const Node* fromNode = fromPort ? graph.getNode(fromPort->node_id) : nullptr;
        const Node* toNode = toPort ? graph.getNode(toPort->node_id) : nullptr;
        // Skip wires incident to muted nodes
        if ((fromNode && graph.isNodeEffectivelyMuted(fromNode->id)) ||
            (toNode && graph.isNodeEffectivelyMuted(toNode->id))) {
            continue;
        }
        GraphProblem gp;
        gp.severity = ProblemSeverity::Error;
        gp.target_kind = ProblemTargetKind::Connection;
        gp.tag = "INVALID WIRE";
        gp.connection_id = conn->id;
        gp.node_id = fromNode ? fromNode->id : (toNode ? toNode->id : static_cast<uint64_t>(-1));
        assignSubgraphContext(gp, fromNode ? fromNode : toNode);
        const std::string fromName = fromNode ? fromNode->name : ("Port #" + std::to_string(conn->from_port));
        const std::string toName = toNode ? toNode->name : ("Port #" + std::to_string(conn->to_port));
        gp.subject = fromName + " -> " + toName;
        const std::string fromRes = fromPort ? resourceDisplayName(gameData, fromPort->resource_key) : "missing";
        const std::string toRes = toPort ? resourceDisplayName(gameData, toPort->resource_key) : "missing";
        gp.message = "Resource mismatch on wire (" + fromRes + " -> " + toRes + ").";
        problems.push_back(std::move(gp));
    }

    // Deterministic canonical sort: Errors -> Warnings -> Bottlenecks, then target kind, node_id, conn_id, port_id, field_id, message.
    std::stable_sort(problems.begin(), problems.end(), [](const GraphProblem& a, const GraphProblem& b) {
        const int sa = severityRank(a.severity);
        const int sb = severityRank(b.severity);
        if (sa != sb) return sa < sb;
        const int ka = targetKindRank(a.target_kind);
        const int kb = targetKindRank(b.target_kind);
        if (ka != kb) return ka < kb;
        if (a.node_id != b.node_id) return a.node_id < b.node_id;
        if (a.connection_id != b.connection_id) return a.connection_id < b.connection_id;
        if (a.port_id != b.port_id) return a.port_id < b.port_id;
        if (a.field_id != b.field_id) return a.field_id < b.field_id;
        if (a.tag != b.tag) return a.tag < b.tag;
        return a.message < b.message;
    });

    return problems;
}

ProblemCounts countProblems(const std::vector<GraphProblem>& problems) {
    ProblemCounts counts;
    for (const GraphProblem& p : problems) {
        switch (p.severity) {
            case ProblemSeverity::Error:      ++counts.errors; break;
            case ProblemSeverity::Warning:    ++counts.warnings; break;
            case ProblemSeverity::Bottleneck: ++counts.bottlenecks; break;
        }
    }
    return counts;
}

namespace {

bool matchesAllTokens(std::string_view haystackLower, const std::vector<std::string>& tokens) {
    for (const std::string& tok : tokens) {
        if (haystackLower.find(tok) == std::string::npos) {
            return false;
        }
    }
    return true;
}

ExplorerNodeEntry buildExplorerNodeEntry(
    const FactoryGraph& graph,
    const FactorySolver& solver,
    const Node& node,
    const std::string& displayName,
    const std::string& machineName) {
    const GameData& gameData = graph.getGameData();

    ExplorerNodeEntry entry;
    entry.node_id = node.id;
    entry.subgraph_id = node.subgraph_id;
    entry.kind = node.kind;
    entry.virtual_resource_key = node.virtual_resource_key;
    entry.display_name = displayName;
    entry.machine_name = machineName;
    entry.machine_key = node.machine_key;
    entry.variant_icon_id = node.isVirtualTerminal() ? std::string{} : resolveNodeMachineVariantIconId(graph, node);
    entry.machine_count = node.machine_count;
    const bool effectivelyMuted = graph.isNodeEffectivelyMuted(node.id);
    entry.muted = effectivelyMuted;

    if (effectivelyMuted) {
        entry.health = ExplorerNodeHealth::Muted;
    } else {
        bool hasError = node.is_unresolved ||
                        !node.machine_constraint_error.empty() ||
                        !node.param_expr_errors.empty();
        bool hasWarning = false;
        bool hasBottleneck = solver.isNodeGoalBottlenecked(node.id);

        if (const gamedata::NodeEval* eval = graph.getNodeEval(node.id)) {
            if (eval->status == gamedata::EvalStatus::ERROR ||
                eval->status == gamedata::EvalStatus::BLOCKED) {
                hasError = true;
            } else if (eval->status == gamedata::EvalStatus::WARNING) {
                hasWarning = true;
            }
        }
        if (const gamedata::NodeMetricsResult* metrics = solver.getNodeMetrics(node.id)) {
            for (const gamedata::MetricDef& mdef : gameData.metrics) {
                const auto* nm = metrics->findMetric(mdef.id);
                if (nm && nm->enabled && nm->status == gamedata::EvalStatus::ERROR) {
                    hasError = true;
                    break;
                }
            }
        }
        auto scanPorts = [&](const std::vector<uint64_t>& portIds) {
            for (uint64_t pid : portIds) {
                const Port* p = graph.getPort(pid);
                if (!p) continue;
                if (!p->constraint_expr_error.empty()) hasError = true;
                if (p->is_unresolved) hasWarning = true;
                if (solver.isGoalBottlenecked(p->id)) hasBottleneck = true;
            }
        };
        scanPorts(node.input_ports);
        scanPorts(node.output_ports);

        if (hasError) {
            entry.health = ExplorerNodeHealth::Error;
        } else if (hasBottleneck) {
            entry.health = ExplorerNodeHealth::Bottleneck;
        } else if (hasWarning) {
            entry.health = ExplorerNodeHealth::Warning;
        } else {
            entry.health = ExplorerNodeHealth::Ok;
        }
    }

    return entry;
}

std::string buildNodeSearchHaystack(
    const FactoryGraph& graph,
    const Node& node,
    const std::string& displayName,
    const std::string& machineName,
    const Recipe* rec,
    std::string_view subgraphPathLower) {
    const GameData& gameData = graph.getGameData();
    std::string haystack = toLowerAscii(displayName);
    if (!subgraphPathLower.empty()) {
        haystack.push_back(' ');
        haystack += subgraphPathLower;
    }
    if (node.isVirtualTerminal()) {
        haystack.push_back(' ');
        haystack += toLowerAscii(node.virtual_resource_key);
        haystack.push_back(' ');
        haystack += toLowerAscii(resourceDisplayName(gameData, node.virtual_resource_key));
        haystack += (node.kind == NodeKind::ResourceSource) ? " import source" : " export sink";
    } else {
        haystack.push_back(' ');
        haystack += toLowerAscii(node.selected_recipe_key);
        if (rec && !rec->name.empty()) {
            haystack.push_back(' ');
            haystack += toLowerAscii(rec->name);
        }
        haystack.push_back(' ');
        haystack += toLowerAscii(machineName);
        haystack.push_back(' ');
        haystack += toLowerAscii(node.machine_key);
    }

    auto appendPorts = [&](const std::vector<uint64_t>& portIds) {
        for (uint64_t pid : portIds) {
            const Port* p = graph.getPort(pid);
            if (!p || p->resource_key.empty()) continue;
            haystack.push_back(' ');
            haystack += toLowerAscii(p->resource_key);
            if (const Resource* res = gameData.findResource(p->resource_key); res && !res->name.empty()) {
                haystack.push_back(' ');
                haystack += toLowerAscii(res->name);
            }
        }
    };
    appendPorts(node.input_ports);
    appendPorts(node.output_ports);
    return haystack;
}

void resolveNodeNames(
    const GameData& gameData,
    const Node& node,
    const Recipe*& recOut,
    std::string& displayNameOut,
    std::string& machineNameOut) {
    recOut = node.isVirtualTerminal() ? nullptr : gameData.findRecipe(node.selected_recipe_key);
    const Machine* mach = node.isVirtualTerminal() ? nullptr : gameData.findMachine(node.machine_key);
    if (node.isVirtualTerminal()) {
        const std::string resName = resourceDisplayName(gameData, node.virtual_resource_key);
        const bool isSource = (node.kind == NodeKind::ResourceSource);
        displayNameOut = !node.name.empty()
            ? node.name
            : (isSource ? (resName + " Import") : (resName + " Export"));
        machineNameOut = isSource ? "Import" : "Export";
    } else {
        displayNameOut = !node.name.empty()
            ? node.name
            : (recOut && !recOut->name.empty() ? recOut->name : node.selected_recipe_key);
        machineNameOut = mach ? mach->name : node.machine_key;
    }
}

} // namespace

std::vector<ExplorerNodeEntry> filterExplorerNodes(
    const FactoryGraph& graph,
    const FactorySolver& solver,
    std::string_view query) {
    const std::vector<std::string> tokens = splitLowerTokens(query);
    const GameData& gameData = graph.getGameData();

    std::vector<const Node*> sortedNodes;
    sortedNodes.reserve(graph.getNodes().size());
    for (const Node& n : graph.getNodes()) {
        sortedNodes.push_back(&n);
    }
    std::sort(sortedNodes.begin(), sortedNodes.end(),
              [](const Node* a, const Node* b) { return a->id < b->id; });

    std::unordered_map<uint64_t, std::string> lowerSgPaths;
    auto getLowerSgPath = [&](uint64_t sgId) -> const std::string& {
        static const std::string kEmpty;
        if (sgId == kRootSubgraphId) return kEmpty;
        auto it = lowerSgPaths.find(sgId);
        if (it == lowerSgPaths.end()) {
            it = lowerSgPaths.emplace(sgId, toLowerAscii(graph.formatSubgraphPath(sgId, " "))).first;
        }
        return it->second;
    };

    std::vector<ExplorerNodeEntry> out;
    out.reserve(sortedNodes.size());

    for (const Node* node : sortedNodes) {
        if (!node) continue;
        const Recipe* rec = nullptr;
        std::string displayName;
        std::string machineName;
        resolveNodeNames(gameData, *node, rec, displayName, machineName);

        if (!tokens.empty()) {
            const std::string haystack = buildNodeSearchHaystack(
                graph, *node, displayName, machineName, rec, getLowerSgPath(node->subgraph_id));
            if (!matchesAllTokens(haystack, tokens)) {
                continue;
            }
        }

        out.push_back(buildExplorerNodeEntry(graph, solver, *node, displayName, machineName));
    }

    return out;
}

ExplorerTree buildExplorerTree(
    const FactoryGraph& graph,
    const FactorySolver& solver,
    std::string_view query) {
    ExplorerTree tree;
    const std::vector<std::string> tokens = splitLowerTokens(query);
    tree.query_active = !tokens.empty();

    const GameData& gameData = graph.getGameData();

    // Group direct child subgraphs by parent_id
    std::unordered_map<uint64_t, std::vector<const Subgraph*>> childSubgraphsByParent;
    for (const Subgraph& sg : graph.getSubgraphs()) {
        const uint64_t parentId =
            (sg.parent_id == kRootSubgraphId || graph.getSubgraph(sg.parent_id) != nullptr)
                ? sg.parent_id
                : kRootSubgraphId;
        childSubgraphsByParent[parentId].push_back(&sg);
    }
    for (auto& [_, list] : childSubgraphsByParent) {
        std::sort(list.begin(), list.end(), [](const Subgraph* a, const Subgraph* b) {
            if (naturalLess(a->name, b->name)) return true;
            if (naturalLess(b->name, a->name)) return false;
            return a->id < b->id;
        });
    }

    // Precompute lowercase subgraph paths for search matching
    std::unordered_map<uint64_t, std::string> lowerSgPaths;
    auto getLowerSgPath = [&](uint64_t sgId) -> const std::string& {
        static const std::string kEmpty;
        if (sgId == kRootSubgraphId) return kEmpty;
        auto it = lowerSgPaths.find(sgId);
        if (it == lowerSgPaths.end()) {
            it = lowerSgPaths.emplace(sgId, toLowerAscii(graph.formatSubgraphPath(sgId, " "))).first;
        }
        return it->second;
    };

    // Group all nodes by subgraph_id (sorted deterministically by node.id)
    std::vector<const Node*> sortedNodes;
    sortedNodes.reserve(graph.getNodes().size());
    for (const Node& n : graph.getNodes()) {
        sortedNodes.push_back(&n);
    }
    std::sort(sortedNodes.begin(), sortedNodes.end(),
              [](const Node* a, const Node* b) { return a->id < b->id; });

    struct NodeRecord {
        ExplorerNodeEntry entry;
        bool matches_query = true;
    };
    std::unordered_map<uint64_t, std::vector<NodeRecord>> nodesBySubgraph;
    for (const Node* node : sortedNodes) {
        if (!node) continue;
        const uint64_t sgId =
            (node->subgraph_id == kRootSubgraphId || graph.getSubgraph(node->subgraph_id) != nullptr)
                ? node->subgraph_id
                : kRootSubgraphId;
        const Recipe* rec = nullptr;
        std::string displayName;
        std::string machineName;
        resolveNodeNames(gameData, *node, rec, displayName, machineName);

        NodeRecord recObj;
        recObj.entry = buildExplorerNodeEntry(graph, solver, *node, displayName, machineName);
        if (tree.query_active) {
            const std::string haystack = buildNodeSearchHaystack(
                graph, *node, displayName, machineName, rec, getLowerSgPath(sgId));
            recObj.matches_query = matchesAllTokens(haystack, tokens);
        }
        nodesBySubgraph[sgId].push_back(std::move(recObj));
    }

    // Track invalid-wire errors per node so subgraph health matches SubgraphCardView
    std::unordered_set<uint64_t> nodesWithInvalidWire;
    for (const Connection& c : graph.getConnections()) {
        if (c.state != WireState::INVALID) continue;
        if (const Port* fp = graph.getPort(c.from_port)) {
            if (!graph.isNodeEffectivelyMuted(fp->node_id)) {
                nodesWithInvalidWire.insert(fp->node_id);
            }
        }
        if (const Port* tp = graph.getPort(c.to_port)) {
            if (!graph.isNodeEffectivelyMuted(tp->node_id)) {
                nodesWithInvalidWire.insert(tp->node_id);
            }
        }
    }

    struct HealthAccum {
        bool hasError = false;
        bool hasBottleneck = false;
        bool hasWarning = false;
        size_t totalNodes = 0;
        size_t mutedNodes = 0;
    };

    std::unordered_set<uint64_t> visited;

    std::function<std::pair<ExplorerSubgraphNode, HealthAccum>(uint64_t)> buildRec =
        [&](uint64_t sgId) -> std::pair<ExplorerSubgraphNode, HealthAccum> {
        ExplorerSubgraphNode out;
        HealthAccum acc;
        out.subgraph_id = sgId;

        if (sgId == kRootSubgraphId) {
            out.parent_id = kRootSubgraphId;
            out.name = "Root";
            out.effectively_muted = false;
        } else if (const Subgraph* sg = graph.getSubgraph(sgId)) {
            out.parent_id = sg->parent_id;
            out.name = sg->name.empty() ? ("Subgraph " + std::to_string(sg->id)) : sg->name;
            out.accent_color = sg->accent_color;
            out.icon = sg->icon;
            out.effectively_muted = graph.isSubgraphEffectivelyMuted(sgId);
            if (tree.query_active) {
                out.direct_matches_query = matchesAllTokens(getLowerSgPath(sgId), tokens);
            }
        }

        // Recurse into direct child subgraphs
        if (auto cIt = childSubgraphsByParent.find(sgId); cIt != childSubgraphsByParent.end()) {
            for (const Subgraph* childSg : cIt->second) {
                if (!childSg || !visited.insert(childSg->id).second) continue;
                auto [childNode, childAcc] = buildRec(childSg->id);
                acc.hasError = acc.hasError || childAcc.hasError;
                acc.hasBottleneck = acc.hasBottleneck || childAcc.hasBottleneck;
                acc.hasWarning = acc.hasWarning || childAcc.hasWarning;
                acc.totalNodes += childAcc.totalNodes;
                acc.mutedNodes += childAcc.mutedNodes;
                out.matched_node_count += childNode.matched_node_count;

                const bool childMatched =
                    !tree.query_active ||
                    childNode.direct_matches_query ||
                    childNode.has_matching_descendant;
                if (childMatched) {
                    if (tree.query_active) {
                        out.has_matching_descendant = true;
                        if (childNode.direct_matches_query) {
                            ++tree.total_matched_subgraphs;
                        }
                    }
                    out.child_subgraphs.push_back(std::move(childNode));
                }
            }
        }

        // Collect direct nodes
        if (auto nIt = nodesBySubgraph.find(sgId); nIt != nodesBySubgraph.end()) {
            for (const NodeRecord& nr : nIt->second) {
                ++acc.totalNodes;
                if (nr.entry.muted) {
                    ++acc.mutedNodes;
                } else {
                    if (nr.entry.health == ExplorerNodeHealth::Error ||
                        nodesWithInvalidWire.contains(nr.entry.node_id)) {
                        acc.hasError = true;
                    } else if (nr.entry.health == ExplorerNodeHealth::Bottleneck) {
                        acc.hasBottleneck = true;
                    } else if (nr.entry.health == ExplorerNodeHealth::Warning) {
                        acc.hasWarning = true;
                    }
                }
                if (!tree.query_active || nr.matches_query) {
                    ++out.matched_node_count;
                    if (tree.query_active) {
                        out.has_matching_descendant = true;
                    }
                    out.direct_nodes.push_back(nr.entry);
                }
            }
        }

        out.total_node_count = acc.totalNodes;

        const bool allDescendantsMuted = (acc.totalNodes > 0 && acc.mutedNodes == acc.totalNodes);
        if (acc.hasError) {
            out.health = ExplorerNodeHealth::Error;
        } else if (acc.hasBottleneck) {
            out.health = ExplorerNodeHealth::Bottleneck;
        } else if (acc.hasWarning) {
            out.health = ExplorerNodeHealth::Warning;
        } else if (out.effectively_muted || allDescendantsMuted) {
            out.health = ExplorerNodeHealth::Muted;
        } else {
            out.health = ExplorerNodeHealth::Ok;
        }

        return {std::move(out), acc};
    };

    visited.insert(kRootSubgraphId);
    auto [rootNode, _] = buildRec(kRootSubgraphId);
    tree.total_matched_nodes = rootNode.matched_node_count;
    tree.root = std::move(rootNode);

    // Find first match in visual DFS order (child subgraphs first, then direct nodes)
    std::function<void(const ExplorerSubgraphNode&)> findFirst =
        [&](const ExplorerSubgraphNode& branch) {
        if (tree.first_match_kind != ExplorerFirstMatchKind::None) return;
        if (branch.subgraph_id != kRootSubgraphId && branch.direct_matches_query) {
            tree.first_match_kind = ExplorerFirstMatchKind::Subgraph;
            tree.first_match_id = branch.subgraph_id;
            return;
        }
        for (const auto& child : branch.child_subgraphs) {
            findFirst(child);
            if (tree.first_match_kind != ExplorerFirstMatchKind::None) return;
        }
        if (!branch.direct_nodes.empty()) {
            tree.first_match_kind = ExplorerFirstMatchKind::Node;
            tree.first_match_id = branch.direct_nodes.front().node_id;
        }
    };
    findFirst(tree.root);

    return tree;
}

#include "core/graph/GraphDiagnostics.h"

#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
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
                break;
            }
            case FormulaProblem::TargetKind::NodeParam: {
                gp.target_kind = ProblemTargetKind::Node;
                const Node* n = graph.getNode(fp.node_id);
                gp.subject = n ? n->name : ("Node #" + std::to_string(fp.node_id));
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

    std::vector<ExplorerNodeEntry> out;
    out.reserve(sortedNodes.size());

    for (const Node* node : sortedNodes) {
        if (!node) continue;
        const Recipe* rec = node->isVirtualTerminal() ? nullptr : gameData.findRecipe(node->selected_recipe_key);
        const Machine* mach = node->isVirtualTerminal() ? nullptr : gameData.findMachine(node->machine_key);

        std::string displayName;
        std::string machineName;
        if (node->isVirtualTerminal()) {
            const std::string resName = resourceDisplayName(gameData, node->virtual_resource_key);
            const bool isSource = (node->kind == NodeKind::ResourceSource);
            displayName = !node->name.empty()
                ? node->name
                : (isSource ? (resName + " Import") : (resName + " Export"));
            machineName = isSource ? "Import" : "Export";
        } else {
            displayName = !node->name.empty()
                ? node->name
                : (rec && !rec->name.empty() ? rec->name : node->selected_recipe_key);
            machineName = mach ? mach->name : node->machine_key;
        }

        if (!tokens.empty()) {
            // Build combined lowercase search haystack for this node (recipe, machine, virtual terminal, port resources).
            std::string haystack = toLowerAscii(displayName);
            if (node->isVirtualTerminal()) {
                haystack.push_back(' ');
                haystack += toLowerAscii(node->virtual_resource_key);
                haystack.push_back(' ');
                haystack += toLowerAscii(resourceDisplayName(gameData, node->virtual_resource_key));
                haystack += (node->kind == NodeKind::ResourceSource) ? " import source" : " export sink";
            } else {
                haystack.push_back(' ');
                haystack += toLowerAscii(node->selected_recipe_key);
                if (rec && !rec->name.empty()) {
                    haystack.push_back(' ');
                    haystack += toLowerAscii(rec->name);
                }
                haystack.push_back(' ');
                haystack += toLowerAscii(machineName);
                haystack.push_back(' ');
                haystack += toLowerAscii(node->machine_key);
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
            appendPorts(node->input_ports);
            appendPorts(node->output_ports);

            bool allMatched = true;
            for (const std::string& tok : tokens) {
                if (haystack.find(tok) == std::string::npos) {
                    allMatched = false;
                    break;
                }
            }
            if (!allMatched) {
                continue;
            }
        }

        ExplorerNodeEntry entry;
        entry.node_id = node->id;
        entry.kind = node->kind;
        entry.virtual_resource_key = node->virtual_resource_key;
        entry.display_name = displayName;
        entry.machine_name = machineName;
        entry.machine_key = node->machine_key;
        entry.variant_icon_id = node->isVirtualTerminal() ? std::string{} : resolveNodeMachineVariantIconId(graph, *node);
        entry.machine_count = node->machine_count;
        const bool effectivelyMuted = graph.isNodeEffectivelyMuted(node->id);
        entry.muted = effectivelyMuted;

        if (effectivelyMuted) {
            entry.health = ExplorerNodeHealth::Muted;
        } else {
            bool hasError = node->is_unresolved ||
                            !node->machine_constraint_error.empty() ||
                            !node->param_expr_errors.empty();
            bool hasWarning = false;
            bool hasBottleneck = solver.isNodeGoalBottlenecked(node->id);

            if (const gamedata::NodeEval* eval = graph.getNodeEval(node->id)) {
                if (eval->status == gamedata::EvalStatus::ERROR ||
                    eval->status == gamedata::EvalStatus::BLOCKED) {
                    hasError = true;
                } else if (eval->status == gamedata::EvalStatus::WARNING) {
                    hasWarning = true;
                }
            }
            if (const gamedata::NodeMetricsResult* metrics = solver.getNodeMetrics(node->id)) {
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
            scanPorts(node->input_ports);
            scanPorts(node->output_ports);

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

        out.push_back(std::move(entry));
    }

    return out;
}

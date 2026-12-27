#include "FactorySolver.h"
#include "FactoryGraph.h"
#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>
#include <queue>

namespace {
    std::mutex g_errorCallbackMutex;
    FactorySolver::ErrorCallback g_errorCallback;
}

void FactorySolver::setErrorCallback(ErrorCallback cb) {
    std::lock_guard<std::mutex> lock(g_errorCallbackMutex);
    g_errorCallback = std::move(cb);
}

namespace {
    using operations_research::MPConstraint;
    using operations_research::MPSolver;
    using operations_research::MPSolverParameters;
    using operations_research::MPVariable;

    // Values with a smaller magnitude are reported as exactly zero.
    constexpr double kZeroEpsilon = 1e-9;

    // Simplex noise below this magnitude in component-scaled coordinates is snapped to zero before unscaling.
    constexpr double kScaledZeroEpsilon = 1e-13;

    // Temporary lower-bound relaxation on the Stage 1 saturation fraction S during Hybrid Filter probes.
    constexpr double kStage1SaturationTolerance = 1e-9;

    // Slack allowed when locking a bottlenecked goal's lower bound in Stage 1 (kept tighter than lockTolerance
    // because Stage 2a minimizes directly against Stage 1 lower bounds).
    double stage1LockTolerance(const double value) {
        return std::max(1e-12, 1e-9 * std::abs(value));
    }

    // Slack allowed when locking in the optimum of a lexicographic stage, so that numerical noise does not
    // render later stages infeasible or trigger GLOP presolve bound-snapping imprecision.
    double lockTolerance(const double value) {
        return std::max(1e-12, 1e-8 * std::abs(value));
    }

    // Minimum headroom above g_p * S* required to classify a Stage 1 goal as non-bottlenecked.
    double stage1GrowEpsilon(const double scaled_goal) {
        return std::max(1e-12, 1e-6 * scaled_goal);
    }

    double cleanValue(const double value) {
        return std::abs(value) < kZeroEpsilon ? 0.0 : value;
    }

    int statusSeverity(const FactorySolver::SolverResultStatus status) {
        switch (status) {
            case FactorySolver::SolverResultStatus::SUCCESS: return 0;
            case FactorySolver::SolverResultStatus::UNBOUNDED: return 1;
            case FactorySolver::SolverResultStatus::INFEASIBLE: return 2;
            case FactorySolver::SolverResultStatus::ERROR_: return 3;
            default: return 3;
        }
    }
}

FactorySolver::FactorySolver(const std::string& solver_name) {
    if (!operations_research::MPSolver::ParseSolverType(solver_name, &m_problemType)) {
        throw std::invalid_argument("Unknown solver type: " + solver_name);
    }

    if (!operations_research::MPSolver::SupportsProblemType(m_problemType)) {
        throw std::runtime_error("Problem type not supported for solver: " + solver_name);
    }

    m_solver = std::make_unique<operations_research::MPSolver>("FactorySolver", m_problemType);
    m_solver->SuppressOutput();
    if (m_problemType == MPSolver::GLOP_LINEAR_PROGRAMMING) {
        // GLOP's default preprocessor_zero_tolerance (1e-9) uses a relative bound comparison while its final
        // solution_feasibility_tolerance (1e-6) checks absolute residuals on '= 0' rows, which can snap tight
        // stage-lock bounds onto perturbed values and fail with IMPRECISE (ABNORMAL), or drop small coefficients
        // in wide-range constraints. Tightening it to 1e-14 prevents both without disabling presolve.
        m_solver->SetSolverSpecificParametersAsString("preprocessor_zero_tolerance: 1e-14");
    }
}

void FactorySolver::clearComponentSolverState() {
    m_portVariables.clear();
    m_portCapMeta.clear();
    m_connectionVariables.clear();
    m_excessVariables.clear();
    m_nonSinkBalanceVariables.clear();
    m_balanceVariables.clear();
    m_constraints.clear();
    m_solution.clear();
    m_useCachedFallbackSolution = false;
    m_cachedPortRates.clear();
    m_cachedExcessRates.clear();
    m_cachedConnRates.clear();
    if (m_relaxedFeasTol && m_solver) {
        m_solver->SetSolverSpecificParametersAsString("preprocessor_zero_tolerance: 1e-14");
        m_relaxedFeasTol = false;
    }
    m_rateScale = 1.0;
    m_resourceScales.clear();
    m_portScales.clear();
    m_connScales.clear();
    m_solver->Clear();
}

double FactorySolver::portScale(const uint64_t port_id) const {
    if (const auto it = m_portScales.find(port_id); it != m_portScales.end()) {
        return it->second;
    }
    return m_rateScale;
}

double FactorySolver::connScale(const uint64_t conn_id) const {
    if (const auto it = m_connScales.find(conn_id); it != m_connScales.end()) {
        return it->second;
    }
    return m_rateScale;
}

void FactorySolver::computeComponentResourceScales(
    const FactoryGraph& factory_graph, const ComponentData& comp) {
    m_resourceScales.clear();
    m_portScales.clear();
    m_connScales.clear();

    // Seed per-resource characteristic scales from positive port & node constraints so every
    // resource in wide-dynamic-range components (e.g. 1e10 EU/t paired with 1e-4 item/s catalysts)
    // stays O(1) in scaled LP coordinates without altering any physical objective or constraint.
    std::unordered_map<std::string, std::pair<double, size_t>> seedLogSum;
    auto addSeed = [&](const std::string& resKey, double rate) {
        if (resKey.empty() || !std::isfinite(rate) || rate <= 0.0) return;
        auto& acc = seedLogSum[resKey];
        acc.first += std::log(rate);
        ++acc.second;
    };

    for (uint64_t pid : comp.ports) {
        const Port* p = factory_graph.getPort(pid);
        if (p && p->user_constraint > 0.0) {
            addSeed(p->resource_key, p->user_constraint);
        }
    }
    for (uint64_t nid : comp.nodes) {
        const Node* node = factory_graph.getNode(nid);
        if (!node || node->machine_constraint <= 0.0) continue;
        uint64_t ref_pid = 0;
        double g_ref = 0.0;
        if (findNodeRefConstraintRate(factory_graph, *node, ref_pid, g_ref) && g_ref > 0.0) {
            if (const Port* rp = factory_graph.getPort(ref_pid)) {
                addSeed(rp->resource_key, g_ref);
            }
        }
    }

    // Build adjacency: resource -> active recipe nodes touching that resource with (amount_per_craft)
    struct NodeResPort {
        std::string res_key;
        double amount = 0.0;
    };
    std::unordered_map<std::string, std::vector<size_t>> resToNodeIndices;
    std::vector<std::vector<NodeResPort>> nodePorts;
    nodePorts.reserve(comp.nodes.size());
    for (uint64_t nid : comp.nodes) {
        const Node* node = factory_graph.getNode(nid);
        if (!node || node->isVirtualTerminal()) continue;
        const gamedata::NodeEval* eval = factory_graph.getNodeEval(nid);
        if (!eval || eval->status == gamedata::EvalStatus::ERROR ||
            !std::isfinite(eval->craft_time_s) || eval->craft_time_s <= 0.0) {
            continue;
        }
        std::vector<NodeResPort> ports;
        auto collect = [&](const std::vector<uint64_t>& pids) {
            for (uint64_t pid : pids) {
                const Port* p = factory_graph.getPort(pid);
                if (!p || !p->active || p->resource_key.empty() ||
                    !std::isfinite(p->amount_per_craft) || p->amount_per_craft <= kZeroEpsilon) {
                    continue;
                }
                ports.push_back(NodeResPort{p->resource_key, p->amount_per_craft});
            }
        };
        collect(node->input_ports);
        collect(node->output_ports);
        if (ports.size() < 2) continue;
        const size_t idx = nodePorts.size();
        for (const auto& nrp : ports) {
            resToNodeIndices[nrp.res_key].push_back(idx);
        }
        nodePorts.push_back(std::move(ports));
    }

    std::queue<std::string> bfsQ;
    for (const auto& [resKey, acc] : seedLogSum) {
        if (acc.second == 0) continue;
        const double s = std::clamp(std::exp(acc.first / static_cast<double>(acc.second)), 1e-18, 1e18);
        if (std::isfinite(s) && s > 0.0) {
            m_resourceScales[resKey] = s;
            bfsQ.push(resKey);
        }
    }

    while (!bfsQ.empty()) {
        const std::string curRes = std::move(bfsQ.front());
        bfsQ.pop();
        const double curScale = m_resourceScales[curRes];
        auto nit = resToNodeIndices.find(curRes);
        if (nit == resToNodeIndices.end()) continue;
        for (size_t nIdx : nit->second) {
            const auto& ports = nodePorts[nIdx];
            double curAmt = 0.0;
            for (const auto& nrp : ports) {
                if (nrp.res_key == curRes && nrp.amount > curAmt) {
                    curAmt = nrp.amount;
                }
            }
            if (curAmt <= kZeroEpsilon) continue;
            for (const auto& nrp : ports) {
                if (m_resourceScales.count(nrp.res_key) > 0) continue;
                const double ratio = nrp.amount / curAmt;
                const double nextScale = std::clamp(curScale * ratio, 1e-18, 1e18);
                if (std::isfinite(nextScale) && nextScale > 0.0) {
                    m_resourceScales[nrp.res_key] = nextScale;
                    bfsQ.push(nrp.res_key);
                }
            }
        }
    }

    m_portScales.reserve(comp.ports.size());
    for (uint64_t pid : comp.ports) {
        const Port* p = factory_graph.getPort(pid);
        if (!p) continue;
        double s = m_rateScale;
        if (!p->resource_key.empty()) {
            if (auto it = m_resourceScales.find(p->resource_key); it != m_resourceScales.end()) {
                s = it->second;
            }
        }
        m_portScales[pid] = s;
    }

    m_connScales.reserve(comp.connections.size());
    for (uint64_t cid : comp.connections) {
        const Connection* c = factory_graph.getConnection(cid);
        if (!c) continue;
        m_connScales[cid] = portScale(c->from_port);
    }
}

bool FactorySolver::isNodeActiveInSolver(const FactoryGraph& factory_graph, const Node& node) {
    if (node.is_unresolved || factory_graph.isNodeEffectivelyMuted(node.id)) return false;
    const gamedata::NodeEval* eval = factory_graph.getNodeEval(node.id);
    if (eval && eval->status == gamedata::EvalStatus::ERROR) {
        return false;
    }
    return true;
}

bool FactorySolver::findReferencePort(const FactoryGraph& factory_graph, const Node& node,
                                      uint64_t& out_port_id, double& out_amount_per_craft) {
    for (uint64_t pid : node.input_ports) {
        const Port* p = factory_graph.getPort(pid);
        if (p && p->active && p->amount_per_craft > kZeroEpsilon) {
            out_port_id = pid;
            out_amount_per_craft = p->amount_per_craft;
            return true;
        }
    }
    for (uint64_t pid : node.output_ports) {
        const Port* p = factory_graph.getPort(pid);
        if (p && p->active && p->amount_per_craft > kZeroEpsilon) {
            out_port_id = pid;
            out_amount_per_craft = p->amount_per_craft;
            return true;
        }
    }
    return false;
}

bool FactorySolver::findNodeRefConstraintRate(const FactoryGraph& factory_graph, const Node& node,
                                              uint64_t& out_ref_port_id, double& out_g_ref) {
    if (node.isVirtualTerminal() || !std::isfinite(node.machine_constraint) || node.machine_constraint < 0.0) {
        return false;
    }
    const gamedata::NodeEval* eval = factory_graph.getNodeEval(node.id);
    if (!eval || eval->status == gamedata::EvalStatus::ERROR ||
        !std::isfinite(eval->craft_time_s) || eval->craft_time_s <= 0.0) {
        return false;
    }
    double a_ref = 0.0;
    if (!findReferencePort(factory_graph, node, out_ref_port_id, a_ref) || a_ref <= 0.0) {
        return false;
    }
    const double g_ref = node.machine_constraint * (a_ref / eval->craft_time_s);
    if (!std::isfinite(g_ref) || g_ref < 0.0) {
        return false;
    }
    out_g_ref = g_ref;
    return true;
}

std::vector<FactorySolver::ComponentData> FactorySolver::partitionComponents(const FactoryGraph& factory_graph) {
    std::vector<ComponentData> components;
    const auto& nodes = factory_graph.getNodes();
    if (nodes.empty()) {
        return components;
    }

    std::vector<uint64_t> all_node_ids;
    all_node_ids.reserve(nodes.size());
    std::unordered_set<uint64_t> valid_nodes;
    valid_nodes.reserve(nodes.size());
    for (const auto& node : nodes) {
        if (!isNodeActiveInSolver(factory_graph, node)) continue;
        all_node_ids.push_back(node.id);
        valid_nodes.insert(node.id);
    }
    std::sort(all_node_ids.begin(), all_node_ids.end());

    std::unordered_map<uint64_t, std::vector<uint64_t>> undir_adj;
    undir_adj.reserve(all_node_ids.size());
    for (uint64_t nid : all_node_ids) {
        undir_adj[nid] = {};
    }

    for (const auto& conn : factory_graph.getConnections()) {
        if (conn.state != WireState::OK) continue;
        const Port* from_port = factory_graph.getPort(conn.from_port);
        const Port* to_port = factory_graph.getPort(conn.to_port);
        if (!from_port || !to_port || !from_port->active || !to_port->active) continue;
        uint64_t u = from_port->node_id;
        uint64_t v = to_port->node_id;
        if (!valid_nodes.count(u) || !valid_nodes.count(v)) continue;
        if (u != v) {
            undir_adj[u].push_back(v);
            undir_adj[v].push_back(u);
        }
    }

    std::unordered_set<uint64_t> visited;
    visited.reserve(all_node_ids.size());
    std::unordered_map<uint64_t, size_t> node_to_component;
    node_to_component.reserve(all_node_ids.size());

    for (uint64_t root : all_node_ids) {
        if (visited.count(root)) continue;

        const size_t comp_idx = components.size();
        ComponentData comp;
        std::queue<uint64_t> q;
        visited.insert(root);
        q.push(root);

        while (!q.empty()) {
            uint64_t u = q.front();
            q.pop();
            comp.nodes.push_back(u);
            comp.node_set.insert(u);
            node_to_component[u] = comp_idx;

            for (uint64_t v : undir_adj[u]) {
                if (!visited.count(v)) {
                    visited.insert(v);
                    q.push(v);
                }
            }
        }

        std::sort(comp.nodes.begin(), comp.nodes.end());

        for (uint64_t nid : comp.nodes) {
            const Node* node = factory_graph.getNode(nid);
            if (!node) continue;
            for (uint64_t pid : node->input_ports) {
                const Port* p = factory_graph.getPort(pid);
                if (!p || !p->active) continue;
                comp.input_ports.insert(pid);
                if (comp.port_set.insert(pid).second) {
                    comp.ports.push_back(pid);
                }
            }
            for (uint64_t pid : node->output_ports) {
                const Port* p = factory_graph.getPort(pid);
                if (!p || !p->active) continue;
                comp.output_ports.insert(pid);
                if (comp.port_set.insert(pid).second) {
                    comp.ports.push_back(pid);
                }
            }
        }
        std::sort(comp.ports.begin(), comp.ports.end());

        components.push_back(std::move(comp));
    }

    // Assign active OK connections to their component in O(1) via node_to_component
    for (const auto& conn : factory_graph.getConnections()) {
        if (conn.state != WireState::OK) continue;
        const Port* from_port = factory_graph.getPort(conn.from_port);
        const Port* to_port = factory_graph.getPort(conn.to_port);
        if (!from_port || !to_port) continue;
        auto from_it = node_to_component.find(from_port->node_id);
        if (from_it == node_to_component.end()) continue;
        auto to_it = node_to_component.find(to_port->node_id);
        if (to_it == node_to_component.end() || from_it->second != to_it->second) continue;

        ComponentData& comp = components[from_it->second];
        if (comp.port_set.count(conn.from_port) && comp.port_set.count(conn.to_port)) {
            comp.connections.push_back(conn.id);
            comp.port_outgoing[conn.from_port].push_back(conn.id);
            comp.port_incoming[conn.to_port].push_back(conn.id);
        }
    }

    for (auto& comp : components) {
        std::sort(comp.connections.begin(), comp.connections.end());
        for (auto& [pid, cids] : comp.port_outgoing) {
            std::sort(cids.begin(), cids.end());
        }
        for (auto& [pid, cids] : comp.port_incoming) {
            std::sort(cids.begin(), cids.end());
        }
    }

    return components;
}

void FactorySolver::analyzeComponent(const FactoryGraph& factory_graph, ComponentData& comp) {
    // Directed node adjacency within K
    std::unordered_map<uint64_t, std::vector<uint64_t>> node_fwd;
    std::unordered_map<uint64_t, std::vector<uint64_t>> node_rev;
    for (uint64_t nid : comp.nodes) {
        node_fwd[nid] = {};
        node_rev[nid] = {};
    }
    for (uint64_t cid : comp.connections) {
        const Connection* conn = factory_graph.getConnection(cid);
        if (!conn) continue;
        const Port* from_p = factory_graph.getPort(conn->from_port);
        const Port* to_p = factory_graph.getPort(conn->to_port);
        if (!from_p || !to_p) continue;
        if (from_p->node_id != to_p->node_id) {
            node_fwd[from_p->node_id].push_back(to_p->node_id);
            node_rev[to_p->node_id].push_back(from_p->node_id);
        }
    }

    auto forwardNodeBFS = [&](uint64_t start_nid) {
        std::unordered_set<uint64_t> visited;
        std::queue<uint64_t> q;
        visited.insert(start_nid);
        q.push(start_nid);
        while (!q.empty()) {
            uint64_t curr = q.front();
            q.pop();
            auto it = node_fwd.find(curr);
            if (it == node_fwd.end()) continue;
            for (uint64_t succ : it->second) {
                if (visited.insert(succ).second) {
                    q.push(succ);
                }
            }
        }
        return visited;
    };

    auto backwardBFS = [&](const std::unordered_set<uint64_t>& seeds) {
        std::unordered_set<uint64_t> visited = seeds;
        std::queue<uint64_t> q;
        for (uint64_t s : seeds) {
            q.push(s);
        }
        while (!q.empty()) {
            uint64_t curr = q.front();
            q.pop();
            auto it = node_rev.find(curr);
            if (it == node_rev.end()) continue;
            for (uint64_t pred : it->second) {
                if (visited.insert(pred).second) {
                    q.push(pred);
                }
            }
        }
        return visited;
    };

    // Identify B_K^raw, B_K^imp, X_K, S_K per Rule R1 (§7.4):
    // - A node is a raw source iff it has >= 1 active output port, 0 active recipe input ports (in:*),
    //   and 0 active extra input ports (xin:*) with an incoming wire.
    // - A node is a sink iff it has >= 1 active input port and 0 active output ports of any kind.
    for (uint64_t nid : comp.nodes) {
        const Node* node = factory_graph.getNode(nid);
        if (!node) continue;

        size_t active_in_count = 0;
        size_t active_recipe_in_count = 0;
        size_t wired_extra_in_count = 0;
        for (uint64_t pid : node->input_ports) {
            if (!comp.input_ports.count(pid)) continue;
            ++active_in_count;
            const Port* p = factory_graph.getPort(pid);
            if (!p) continue;
            if (p->slot_key.rfind("xin:", 0) == 0) {
                auto inc_it = comp.port_incoming.find(pid);
                if (inc_it != comp.port_incoming.end() && !inc_it->second.empty()) {
                    ++wired_extra_in_count;
                }
            } else {
                ++active_recipe_in_count;
            }
        }

        size_t active_out_count = 0;
        for (uint64_t pid : node->output_ports) {
            if (comp.output_ports.count(pid)) {
                ++active_out_count;
            }
        }

        const bool is_raw_node = (active_out_count >= 1) &&
                                 (active_recipe_in_count == 0) &&
                                 (wired_extra_in_count == 0);
        if (is_raw_node) {
            comp.raw_nodes.insert(nid);
            for (uint64_t pid : node->output_ports) {
                if (comp.output_ports.count(pid)) {
                    comp.raw_ports.insert(pid);
                }
            }
        }

        const bool is_sink_node = (active_in_count >= 1) && (active_out_count == 0);
        if (is_sink_node) {
            comp.sink_nodes.insert(nid);
        }
    }

    for (uint64_t pid : comp.input_ports) {
        if (comp.port_incoming.find(pid) == comp.port_incoming.end()) {
            comp.imp_ports.insert(pid);
        }
    }

    for (uint64_t pid : comp.output_ports) {
        if (comp.port_outgoing.find(pid) == comp.port_outgoing.end()) {
            comp.export_ports.insert(pid);
        }
    }

    // Step 1 of AUTO Resolution: Non-boundary ports, ResourceSink terminals, explicit modes, and non-raw AUTO node constraints
    for (uint64_t pid : comp.ports) {
        const Port* p = factory_graph.getPort(pid);
        if (!p) continue;
        const Node* owner = factory_graph.getNode(p->node_id);
        if (p->constraint_mode != ConstraintMode::AUTO) {
            comp.resolved_modes[pid] = p->constraint_mode;
        } else if (owner && owner->kind == NodeKind::ResourceSink) {
            // Virtual ResourceSink (Export) mirrors an export port X_K:
            // positively constrained AUTO pulls as TARGET; zero/unconstrained stays LIMIT (passive sink).
            comp.resolved_modes[pid] = (p->user_constraint > 0.0)
                ? ConstraintMode::TARGET
                : ConstraintMode::LIMIT;
        } else if (comp.input_ports.count(pid) && !comp.imp_ports.count(pid)) {
            comp.resolved_modes[pid] = ConstraintMode::LIMIT;
        } else if (comp.output_ports.count(pid) && !comp.raw_ports.count(pid)) {
            comp.resolved_modes[pid] = ConstraintMode::TARGET;
        }
    }

    // Step 1b: Explicit node machine constraints (only rated machine_constraint >= 0; no unrated node PUSH)
    std::unordered_map<uint64_t, std::pair<uint64_t, double>> node_ref_constraints; // nid -> (ref_pid, g_ref)
    for (uint64_t nid : comp.nodes) {
        const Node* node = factory_graph.getNode(nid);
        if (!node) continue;
        uint64_t ref_pid = 0;
        double g_ref = 0.0;
        if (!findNodeRefConstraintRate(factory_graph, *node, ref_pid, g_ref)) {
            continue;
        }
        node_ref_constraints[nid] = {ref_pid, g_ref};
        if (node->machine_constraint_mode != ConstraintMode::AUTO) {
            comp.resolved_node_modes[nid] = node->machine_constraint_mode;
        }
    }

    // Step 1c: Intermediate / export AUTO node machine constraints (has active inputs and active outputs)
    // Resolves to LIMIT if g_n == 0, if node has a positive TARGET on one of its own ports,
    // if another pre-resolved effective TARGET exists strictly downstream of n, or if another
    // positive AUTO intermediate/export node exists strictly downstream of n; otherwise TARGET.
    std::unordered_set<uint64_t> nodes_with_port_target;
    std::unordered_set<uint64_t> pre_target_nodes;
    for (uint64_t pid : comp.ports) {
        const Port* p = factory_graph.getPort(pid);
        if (!p || p->user_constraint <= 0.0) continue;
        auto mode_it = comp.resolved_modes.find(pid);
        if (mode_it != comp.resolved_modes.end() && mode_it->second == ConstraintMode::TARGET) {
            nodes_with_port_target.insert(p->node_id);
            pre_target_nodes.insert(p->node_id);
        }
    }
    for (const auto& [nid, ref_info] : node_ref_constraints) {
        const Node* node = factory_graph.getNode(nid);
        auto mode_it = comp.resolved_node_modes.find(nid);
        if (node && node->machine_constraint > 0.0 &&
            mode_it != comp.resolved_node_modes.end() &&
            mode_it->second == ConstraintMode::TARGET) {
            pre_target_nodes.insert(nid);
        }
    }

    std::vector<uint64_t> positive_auto_intermediate_nodes;
    for (uint64_t nid : comp.nodes) {
        if (!node_ref_constraints.count(nid)) continue;
        if (comp.raw_nodes.count(nid) || comp.sink_nodes.count(nid)) continue;
        const Node* node = factory_graph.getNode(nid);
        if (!node || node->machine_constraint_mode != ConstraintMode::AUTO) continue;
        if (node->machine_constraint <= 0.0) {
            comp.resolved_node_modes[nid] = ConstraintMode::LIMIT;
        } else {
            positive_auto_intermediate_nodes.push_back(nid);
        }
    }

    if (!positive_auto_intermediate_nodes.empty()) {
        std::unordered_map<uint64_t, std::unordered_set<uint64_t>> fwd_reach;
        for (uint64_t nid : positive_auto_intermediate_nodes) {
            fwd_reach[nid] = forwardNodeBFS(nid);
        }
        for (uint64_t tid : pre_target_nodes) {
            if (!fwd_reach.count(tid)) {
                fwd_reach[tid] = forwardNodeBFS(tid);
            }
        }
        for (uint64_t nid : positive_auto_intermediate_nodes) {
            bool resolves_to_limit = nodes_with_port_target.count(nid) > 0;
            if (!resolves_to_limit) {
                for (uint64_t tid : pre_target_nodes) {
                    if (tid == nid) continue;
                    const bool tid_downstream = fwd_reach[nid].count(tid) > 0;
                    const bool nid_downstream_of_tid = fwd_reach[tid].count(nid) > 0;
                    if (tid_downstream && !nid_downstream_of_tid) {
                        resolves_to_limit = true;
                        break;
                    }
                }
            }
            if (!resolves_to_limit) {
                for (uint64_t other : positive_auto_intermediate_nodes) {
                    if (other == nid) continue;
                    const bool other_downstream = fwd_reach[nid].count(other) > 0;
                    const bool nid_downstream_of_other = fwd_reach[other].count(nid) > 0;
                    if (other_downstream && !nid_downstream_of_other) {
                        resolves_to_limit = true;
                        break;
                    }
                }
            }
            comp.resolved_node_modes[nid] =
                resolves_to_limit ? ConstraintMode::LIMIT : ConstraintMode::TARGET;
        }
    }

    // Step 1d: Sink AUTO node machine constraints (0 active outputs)
    bool has_target_or_explicit_push = false;
    for (uint64_t pid : comp.ports) {
        const Port* p = factory_graph.getPort(pid);
        if (!p) continue;
        auto mode_it = comp.resolved_modes.find(pid);
        if (p->user_constraint > 0.0 && mode_it != comp.resolved_modes.end() &&
            mode_it->second == ConstraintMode::TARGET) {
            has_target_or_explicit_push = true;
            break;
        }
        if (p->constraint_mode == ConstraintMode::PUSH &&
            (p->user_constraint > 0.0 || p->user_constraint < 0.0)) {
            has_target_or_explicit_push = true;
            break;
        }
    }
    if (!has_target_or_explicit_push) {
        for (const auto& [nid, ref_info] : node_ref_constraints) {
            const Node* node = factory_graph.getNode(nid);
            if (!node || node->machine_constraint <= 0.0) continue;
            auto mode_it = comp.resolved_node_modes.find(nid);
            if (mode_it != comp.resolved_node_modes.end() &&
                (mode_it->second == ConstraintMode::TARGET ||
                 (node->machine_constraint_mode == ConstraintMode::PUSH))) {
                has_target_or_explicit_push = true;
                break;
            }
        }
    }

    for (uint64_t nid : comp.nodes) {
        if (!node_ref_constraints.count(nid) || !comp.sink_nodes.count(nid)) continue;
        const Node* node = factory_graph.getNode(nid);
        if (!node || node->machine_constraint_mode != ConstraintMode::AUTO) continue;
        if (node->machine_constraint <= 0.0 || has_target_or_explicit_push) {
            comp.resolved_node_modes[nid] = ConstraintMode::LIMIT;
        } else {
            comp.resolved_node_modes[nid] = ConstraintMode::TARGET;
        }
    }

    // Step 2 of AUTO Resolution: Compute S+_K
    const std::unordered_set<uint64_t> R_sink = backwardBFS(comp.sink_nodes);
    std::unordered_set<uint64_t> B_seeds;
    for (uint64_t pid : comp.export_ports) {
        if (const Port* p = factory_graph.getPort(pid)) {
            B_seeds.insert(p->node_id);
        }
    }
    for (uint64_t pid : comp.ports) {
        const Port* p = factory_graph.getPort(pid);
        if (!p) continue;
        auto mode_it = comp.resolved_modes.find(pid);
        if (p->user_constraint > 0.0 && mode_it != comp.resolved_modes.end() &&
            mode_it->second == ConstraintMode::TARGET) {
            B_seeds.insert(p->node_id);
        }
        if (p->constraint_mode == ConstraintMode::PUSH &&
            (p->user_constraint > 0.0 || p->user_constraint < 0.0)) {
            B_seeds.insert(p->node_id);
        }
    }
    for (const auto& [nid, ref_info] : node_ref_constraints) {
        const Node* node = factory_graph.getNode(nid);
        if (!node || node->machine_constraint <= 0.0) continue;
        auto mode_it = comp.resolved_node_modes.find(nid);
        if (mode_it != comp.resolved_node_modes.end() && mode_it->second == ConstraintMode::TARGET) {
            B_seeds.insert(nid);
        }
        if (node->machine_constraint_mode == ConstraintMode::PUSH) {
            B_seeds.insert(nid);
        }
    }
    for (uint64_t nid : comp.nodes) {
        if (!R_sink.count(nid)) {
            B_seeds.insert(nid);
        }
    }
    const std::unordered_set<uint64_t> rev_B = backwardBFS(B_seeds);
    for (uint64_t nid : R_sink) {
        if (!rev_B.count(nid)) {
            comp.sink_dedicated_nodes.insert(nid);
        }
    }

    // Forward port BFS helper for Step 3 and Z_K
    auto forwardPortBFS = [&](const std::vector<uint64_t>& seed_ports,
                              const bool restrict_to_non_target_serving) {
        std::unordered_set<uint64_t> visited;
        std::queue<uint64_t> q;
        for (uint64_t sp : seed_ports) {
            if (visited.insert(sp).second) {
                q.push(sp);
            }
        }
        while (!q.empty()) {
            uint64_t curr_p = q.front();
            q.pop();

            if (comp.output_ports.count(curr_p)) {
                auto out_it = comp.port_outgoing.find(curr_p);
                if (out_it != comp.port_outgoing.end()) {
                    for (uint64_t cid : out_it->second) {
                        const Connection* conn = factory_graph.getConnection(cid);
                        if (conn && visited.insert(conn->to_port).second) {
                            q.push(conn->to_port);
                        }
                    }
                }
            } else if (comp.input_ports.count(curr_p)) {
                const Port* p = factory_graph.getPort(curr_p);
                if (!p) continue;
                if (restrict_to_non_target_serving && comp.target_serving_nodes.count(p->node_id)) {
                    continue;
                }
                const Node* node = factory_graph.getNode(p->node_id);
                if (!node) continue;
                for (uint64_t out_pid : node->output_ports) {
                    if (!comp.output_ports.count(out_pid)) continue;
                    if (visited.insert(out_pid).second) {
                        q.push(out_pid);
                    }
                }
            }
        }
        return visited;
    };

    // Step 3 of AUTO Resolution: Boundary supply ports (B_K^raw U B_K^imp) and raw source AUTO node constraints
    bool has_effective_targets = false;
    for (uint64_t pid : comp.ports) {
        const Port* p = factory_graph.getPort(pid);
        if (!p || p->user_constraint <= 0.0) continue;
        auto mode_it = comp.resolved_modes.find(pid);
        if (mode_it != comp.resolved_modes.end() && mode_it->second == ConstraintMode::TARGET) {
            has_effective_targets = true;
            break;
        }
    }
    if (!has_effective_targets) {
        for (const auto& [nid, ref_info] : node_ref_constraints) {
            const Node* node = factory_graph.getNode(nid);
            if (!node || node->machine_constraint <= 0.0) continue;
            auto mode_it = comp.resolved_node_modes.find(nid);
            if (mode_it != comp.resolved_node_modes.end() && mode_it->second == ConstraintMode::TARGET) {
                has_effective_targets = true;
                break;
            }
        }
    }

    if (has_effective_targets) {
        for (uint64_t pid : comp.ports) {
            if (comp.resolved_modes.count(pid)) continue;
            const Port* p = factory_graph.getPort(pid);
            if (!p || p->constraint_mode != ConstraintMode::AUTO) continue;
            if (comp.raw_ports.count(pid) || comp.imp_ports.count(pid)) {
                comp.resolved_modes[pid] = ConstraintMode::LIMIT;
            }
        }
        for (uint64_t nid : comp.nodes) {
            if (!node_ref_constraints.count(nid) || !comp.raw_nodes.count(nid)) continue;
            const Node* node = factory_graph.getNode(nid);
            if (!node || node->machine_constraint_mode != ConstraintMode::AUTO) continue;
            comp.resolved_node_modes[nid] = ConstraintMode::LIMIT;
        }
    } else {
        // Precompute ports reachable from non-sink-dedicated nodes (N_K \ S+_K)
        std::vector<uint64_t> non_sink_seed_ports;
        for (uint64_t nid : comp.nodes) {
            if (comp.sink_dedicated_nodes.count(nid)) continue;
            const Node* node = factory_graph.getNode(nid);
            if (!node) continue;
            for (uint64_t out_pid : node->output_ports) {
                if (comp.output_ports.count(out_pid)) {
                    non_sink_seed_ports.push_back(out_pid);
                }
            }
        }
        const std::unordered_set<uint64_t> ports_from_non_sink =
            forwardPortBFS(non_sink_seed_ports, /*restrict_to_non_target_serving=*/false);

        const bool has_non_sink_nodes = comp.sink_dedicated_nodes.size() < comp.nodes.size();

        auto shouldDemoteAuxSinkSupplier = [&](uint64_t owner_nid,
                                               const std::vector<uint64_t>& seed_ports) -> bool {
            if (!has_non_sink_nodes || !comp.sink_dedicated_nodes.count(owner_nid)) {
                return false;
            }
            const std::unordered_set<uint64_t> reached =
                forwardPortBFS(seed_ports, /*restrict_to_non_target_serving=*/false);

            bool reached_any_sink = false;
            bool all_reached_sinks_qualify = true;

            for (uint64_t sink_nid : comp.sink_nodes) {
                const Node* sink_node = factory_graph.getNode(sink_nid);
                if (!sink_node) continue;

                bool sink_reached = false;
                bool reached_port_overlaps_main = false;
                bool sink_has_other_main_port = false;

                for (uint64_t in_pid : sink_node->input_ports) {
                    if (!comp.input_ports.count(in_pid)) continue;

                    const bool from_seed = reached.count(in_pid) > 0;
                    const bool from_main = ports_from_non_sink.count(in_pid) > 0;

                    if (from_seed) {
                        sink_reached = true;
                        if (from_main) {
                            reached_port_overlaps_main = true;
                        }
                    } else if (from_main) {
                        sink_has_other_main_port = true;
                    }
                }

                if (sink_reached) {
                    reached_any_sink = true;
                    if (reached_port_overlaps_main || !sink_has_other_main_port) {
                        all_reached_sinks_qualify = false;
                        break;
                    }
                }
            }

            return reached_any_sink && all_reached_sinks_qualify;
        };

        for (uint64_t pid : comp.ports) {
            if (comp.resolved_modes.count(pid)) continue;
            const Port* p = factory_graph.getPort(pid);
            if (!p || p->constraint_mode != ConstraintMode::AUTO) continue;
            if (!comp.raw_ports.count(pid) && !comp.imp_ports.count(pid)) continue;

            const bool demote = shouldDemoteAuxSinkSupplier(p->node_id, {pid});
            comp.resolved_modes[pid] = demote ? ConstraintMode::LIMIT : ConstraintMode::PUSH;
        }

        for (uint64_t nid : comp.nodes) {
            if (!node_ref_constraints.count(nid) || !comp.raw_nodes.count(nid)) continue;
            const Node* node = factory_graph.getNode(nid);
            if (!node || node->machine_constraint_mode != ConstraintMode::AUTO) continue;
            if (node->machine_constraint <= 0.0) {
                comp.resolved_node_modes[nid] = ConstraintMode::LIMIT;
                continue;
            }
            std::vector<uint64_t> out_seeds;
            for (uint64_t out_pid : node->output_ports) {
                if (comp.output_ports.count(out_pid)) {
                    out_seeds.push_back(out_pid);
                }
            }
            const bool demote = shouldDemoteAuxSinkSupplier(nid, out_seeds);
            comp.resolved_node_modes[nid] = demote ? ConstraintMode::LIMIT : ConstraintMode::PUSH;
        }
    }

    // Active goals G_K (port goals + node machine-count goals)
    for (uint64_t pid : comp.ports) {
        const Port* p = factory_graph.getPort(pid);
        if (!p || p->user_constraint <= 0.0) continue;
        const ConstraintMode mode = comp.resolved_modes[pid];
        if (mode == ConstraintMode::TARGET || mode == ConstraintMode::PUSH) {
            comp.active_goals.push_back(ActiveGoal{false, pid, pid, p->user_constraint, mode});
        }
    }
    for (uint64_t nid : comp.nodes) {
        auto ref_it = node_ref_constraints.find(nid);
        if (ref_it == node_ref_constraints.end()) continue;
        const Node* node = factory_graph.getNode(nid);
        if (!node || node->machine_constraint <= 0.0) continue;
        auto mode_it = comp.resolved_node_modes.find(nid);
        if (mode_it == comp.resolved_node_modes.end()) continue;
        const ConstraintMode mode = mode_it->second;
        if ((mode == ConstraintMode::TARGET || mode == ConstraintMode::PUSH) &&
            ref_it->second.second > 0.0) {
            comp.active_goals.push_back(
                ActiveGoal{true, nid, ref_it->second.first, ref_it->second.second, mode});
        }
    }

    // Target-serving subgraph T_K = BackwardBFS({v(g) | g in G_K and mode(g) == TARGET}) \ S+_K
    std::unordered_set<uint64_t> target_goal_ports;
    std::unordered_set<uint64_t> target_goal_nodes;
    std::unordered_set<uint64_t> target_node_seeds;
    for (const ActiveGoal& goal : comp.active_goals) {
        if (goal.mode == ConstraintMode::TARGET) {
            if (goal.is_node) {
                target_goal_nodes.insert(goal.entity_id);
                target_node_seeds.insert(goal.entity_id);
            } else {
                target_goal_ports.insert(goal.entity_id);
                if (const Port* p = factory_graph.getPort(goal.entity_id)) {
                    target_node_seeds.insert(p->node_id);
                }
            }
        }
    }
    const std::unordered_set<uint64_t> rev_targets = backwardBFS(target_node_seeds);
    for (uint64_t nid : rev_targets) {
        if (!comp.sink_dedicated_nodes.count(nid)) {
            comp.target_serving_nodes.insert(nid);
        }
    }

    // No-overflow port set Z_K (and intermediate single-path target-serving ports that cannot shed excess)
    std::vector<uint64_t> rated_push_seeds;
    std::vector<uint64_t> unrated_push_seeds;
    for (uint64_t pid : comp.ports) {
        const Port* p = factory_graph.getPort(pid);
        if (!p) continue;
        if (comp.resolved_modes[pid] == ConstraintMode::PUSH && p->user_constraint > 0.0) {
            rated_push_seeds.push_back(pid);
        } else if (p->constraint_mode == ConstraintMode::PUSH && p->user_constraint < 0.0) {
            unrated_push_seeds.push_back(pid);
        }
    }
    for (uint64_t nid : comp.nodes) {
        const Node* node = factory_graph.getNode(nid);
        if (!node || node->machine_constraint <= 0.0) continue;
        auto mode_it = comp.resolved_node_modes.find(nid);
        if (mode_it != comp.resolved_node_modes.end() && mode_it->second == ConstraintMode::PUSH) {
            for (uint64_t out_pid : node->output_ports) {
                if (comp.output_ports.count(out_pid)) {
                    rated_push_seeds.push_back(out_pid);
                }
            }
        }
    }

    const std::unordered_set<uint64_t> cl_rated =
        forwardPortBFS(rated_push_seeds, /*restrict_to_non_target_serving=*/false);
    const std::unordered_set<uint64_t> cl_unrated =
        forwardPortBFS(unrated_push_seeds, /*restrict_to_non_target_serving=*/true);
    const std::unordered_set<uint64_t> cl_unrated_full = unrated_push_seeds.empty()
        ? std::unordered_set<uint64_t>{}
        : forwardPortBFS(unrated_push_seeds, /*restrict_to_non_target_serving=*/false);

    for (uint64_t pid : comp.output_ports) {
        auto out_it = comp.port_outgoing.find(pid);
        if (out_it == comp.port_outgoing.end() || out_it->second.empty()) continue;

        if (cl_rated.count(pid) || cl_unrated.count(pid)) {
            comp.no_overflow_ports.insert(pid);
            continue;
        }

        const Port* p = factory_graph.getPort(pid);
        if (!p || !comp.target_serving_nodes.count(p->node_id)) {
            comp.no_overflow_ports.insert(pid);
            continue;
        }

        // Within T_K \ Z_K, wired excess E_p > 0 is only needed when node(p) can be driven independently of W+(p):
        //  (a) p itself is an active TARGET goal,
        //  (b) node(p) has an active TARGET machine-count constraint (ADD-5 Rule 3 parity),
        //  (c) an active input port of node(p) is an active TARGET goal,
        //  (d) another active output port q != p of node(p) serves a TARGET (q in target_goal_ports or feeds T_K), or
        //  (e) p is reachable from an unrated PUSH port (e.g. byproduct recycling into T_K).
        // Otherwise (e.g. single-output intermediate nodes in T_K), E_p = 0 prevents multi-input waste compression.
        bool can_shed_excess = target_goal_ports.count(pid) > 0 ||
                               target_goal_nodes.count(p->node_id) > 0 ||
                               cl_unrated_full.count(pid) > 0;
        if (!can_shed_excess) {
            if (const Node* node = factory_graph.getNode(p->node_id)) {
                for (uint64_t in_pid : node->input_ports) {
                    if (target_goal_ports.count(in_pid)) {
                        can_shed_excess = true;
                        break;
                    }
                }
                if (!can_shed_excess) {
                    for (uint64_t other_out : node->output_ports) {
                        if (other_out == pid || !comp.output_ports.count(other_out)) continue;
                        if (target_goal_ports.count(other_out)) {
                            can_shed_excess = true;
                            break;
                        }
                        auto other_wires = comp.port_outgoing.find(other_out);
                        if (other_wires != comp.port_outgoing.end()) {
                            for (uint64_t cid : other_wires->second) {
                                const Connection* conn = factory_graph.getConnection(cid);
                                const Port* to_p = conn ? factory_graph.getPort(conn->to_port) : nullptr;
                                if (to_p && comp.target_serving_nodes.count(to_p->node_id)) {
                                    can_shed_excess = true;
                                    break;
                                }
                            }
                        }
                        if (can_shed_excess) break;
                    }
                }
            }
        }
        if (!can_shed_excess) {
            comp.no_overflow_ports.insert(pid);
        }
    }
}

std::unordered_map<uint64_t, ConstraintMode> FactorySolver::resolveConstraintModes(
    const FactoryGraph& factory_graph) {
    std::unordered_map<uint64_t, ConstraintMode> result;
    auto components = partitionComponents(factory_graph);
    for (auto& comp : components) {
        analyzeComponent(factory_graph, comp);
        for (const auto& [pid, mode] : comp.resolved_modes) {
            result[pid] = mode;
        }
    }
    return result;
}

std::unordered_map<uint64_t, ConstraintMode> FactorySolver::resolveNodeConstraintModes(
    const FactoryGraph& factory_graph) {
    std::unordered_map<uint64_t, ConstraintMode> result;
    auto components = partitionComponents(factory_graph);
    for (auto& comp : components) {
        analyzeComponent(factory_graph, comp);
        for (const auto& [nid, mode] : comp.resolved_node_modes) {
            result[nid] = mode;
        }
    }
    return result;
}

FactorySolver::ConstraintKind FactorySolver::classifyConstraint(
    const FactoryGraph& factory_graph, const Port& port) {
    const auto modes = resolveConstraintModes(factory_graph);
    auto it = modes.find(port.id);
    if (it != modes.end()) {
        switch (it->second) {
            case ConstraintMode::LIMIT: return ConstraintKind::LIMIT;
            case ConstraintMode::TARGET: return ConstraintKind::TARGET;
            case ConstraintMode::PUSH: return ConstraintKind::PUSH;
            case ConstraintMode::AUTO: break;
        }
    }
    if (factory_graph.isInputPort(port.id)) {
        return ConstraintKind::LIMIT;
    }
    const Node* node = factory_graph.getNode(port.node_id);
    if (!node) {
        return ConstraintKind::TARGET;
    }
    const bool has_active_recipe_in = std::any_of(
        node->input_ports.begin(), node->input_ports.end(),
        [&](const uint64_t input_id) {
            const Port* input = factory_graph.getPort(input_id);
            return input && input->active && input->slot_key.rfind("xin:", 0) != 0;
        });
    return !has_active_recipe_in ? ConstraintKind::LIMIT : ConstraintKind::TARGET;
}

ConstraintMode FactorySolver::getResolvedConstraintMode(const uint64_t port_id) const {
    auto it = m_resolvedModes.find(port_id);
    return it != m_resolvedModes.end() ? it->second : ConstraintMode::AUTO;
}

ConstraintMode FactorySolver::getResolvedNodeConstraintMode(const uint64_t node_id) const {
    auto it = m_resolvedNodeModes.find(node_id);
    return it != m_resolvedNodeModes.end() ? it->second : ConstraintMode::AUTO;
}

double FactorySolver::getGoalSaturation(const uint64_t port_id) const {
    auto it = m_goalSaturations.find(port_id);
    return it != m_goalSaturations.end() ? it->second : -1.0;
}

bool FactorySolver::isGoalBottlenecked(const uint64_t port_id) const {
    auto it = m_goalSaturations.find(port_id);
    return it != m_goalSaturations.end() && it->second < 1.0 - 1e-6;
}

double FactorySolver::getNodeGoalSaturation(const uint64_t node_id) const {
    auto it = m_nodeGoalSaturations.find(node_id);
    return it != m_nodeGoalSaturations.end() ? it->second : -1.0;
}

bool FactorySolver::isNodeGoalBottlenecked(const uint64_t node_id) const {
    auto it = m_nodeGoalSaturations.find(node_id);
    return it != m_nodeGoalSaturations.end() && it->second < 1.0 - 1e-6;
}

const std::vector<FactorySolver::BottleneckCause>& FactorySolver::getPortBottleneckCauses(
    const uint64_t port_id) const {
    static const std::vector<BottleneckCause> kEmpty;
    auto it = m_portBottleneckCauses.find(port_id);
    return it != m_portBottleneckCauses.end() ? it->second : kEmpty;
}

const std::vector<FactorySolver::BottleneckCause>& FactorySolver::getNodeBottleneckCauses(
    const uint64_t node_id) const {
    static const std::vector<BottleneckCause> kEmpty;
    auto it = m_nodeBottleneckCauses.find(node_id);
    return it != m_nodeBottleneckCauses.end() ? it->second : kEmpty;
}

bool FactorySolver::isPortBindingCap(const uint64_t port_id) const {
    return m_bindingCapPorts.count(port_id) > 0;
}

bool FactorySolver::isNodeMachineBindingCap(const uint64_t node_id) const {
    return m_bindingCapNodes.count(node_id) > 0;
}

const gamedata::NodeMetricsResult* FactorySolver::getNodeMetrics(const uint64_t node_id) const {
    auto it = m_nodeMetrics.find(node_id);
    return it != m_nodeMetrics.end() ? &it->second : nullptr;
}

void FactorySolver::evaluatePostSolveMetrics(
    const FactoryGraph& factory_graph,
    const std::unordered_set<uint64_t>& failed_nodes) {
    m_nodeMetrics.clear();
    m_totals.clear();

    std::vector<gamedata::NodeMetricsResult> allResults;
    allResults.reserve(factory_graph.getNodes().size());

    const auto& pkg = factory_graph.getGameData();
    const auto& resolvedGlobals = factory_graph.getResolvedGlobals();

    for (const auto& node : factory_graph.getNodes()) {
        if (failed_nodes.count(node.id) > 0) continue;
        if (node.isVirtualTerminal()) continue;
        if (!isNodeActiveInSolver(factory_graph, node)) continue;
        const gamedata::NodeEval* eval = factory_graph.getNodeEval(node.id);
        if (!eval) continue;

        gamedata::NodeMetricsResult mres = gamedata::evaluateNodeMetrics(
            pkg, node.machine_key, node.selected_recipe_key,
            *eval, node.machine_count, node.crafts,
            resolvedGlobals, node.name);

        allResults.push_back(mres);
        m_nodeMetrics[node.id] = std::move(mres);
    }

    m_totals = gamedata::aggregateMetricTotals(pkg, allResults);
}

FactorySolver::SolverResult FactorySolver::solve(FactoryGraph& factory_graph) {
    clearComponentSolverState();
    m_resolvedModes.clear();
    m_resolvedNodeModes.clear();
    m_goalSaturations.clear();
    m_nodeGoalSaturations.clear();
    m_portBottleneckCauses.clear();
    m_nodeBottleneckCauses.clear();
    m_bindingCapPorts.clear();
    m_bindingCapNodes.clear();
    m_nodeMetrics.clear();
    m_totals.clear();

    absl::Time t_start = absl::Now();
    double setup_ms = 0.0;
    double solve_ms = 0.0;
    double update_ms = 0.0;

    try {
        absl::Time t_part_start = absl::Now();
        factory_graph.evaluateDirtyNodes();
        auto components = partitionComponents(factory_graph);

        std::unordered_set<uint64_t> covered_nodes;
        covered_nodes.reserve(factory_graph.getNodes().size());
        std::unordered_set<uint64_t> covered_ports;
        covered_ports.reserve(factory_graph.getPorts().size());
        std::unordered_set<uint64_t> covered_conns;
        covered_conns.reserve(factory_graph.getConnections().size());
        for (auto& comp : components) {
            analyzeComponent(factory_graph, comp);
            for (const auto& [pid, mode] : comp.resolved_modes) {
                m_resolvedModes[pid] = mode;
            }
            for (const auto& [nid, mode] : comp.resolved_node_modes) {
                m_resolvedNodeModes[nid] = mode;
            }
            covered_nodes.insert(comp.nodes.begin(), comp.nodes.end());
            covered_ports.insert(comp.ports.begin(), comp.ports.end());
            covered_conns.insert(comp.connections.begin(), comp.connections.end());
        }
        setup_ms += absl::ToDoubleMilliseconds(absl::Now() - t_part_start);

        // Zero any inactive/orphan nodes, ports, and connections
        absl::Time t_orphan_start = absl::Now();
        for (const auto& node : factory_graph.getNodes()) {
            if (!covered_nodes.count(node.id)) {
                if (Node* gn = factory_graph.getNode(node.id)) {
                    gn->machine_count = 0.0;
                    gn->crafts = 0.0;
                }
            }
        }
        for (const auto& port : factory_graph.getPorts()) {
            if (!covered_ports.count(port.id)) {
                if (Port* gp = factory_graph.getPort(port.id)) {
                    gp->rate = 0.0;
                    gp->excess_rate = 0.0;
                }
            }
        }
        for (const auto& conn : factory_graph.getConnections()) {
            if (!covered_conns.count(conn.id)) {
                if (Connection* gc = factory_graph.getConnection(conn.id)) {
                    gc->rate = 0.0;
                }
            }
        }
        update_ms += absl::ToDoubleMilliseconds(absl::Now() - t_orphan_start);

        SolverResultStatus overall_result = SolverResultStatus::SUCCESS;
        std::unordered_set<uint64_t> failed_nodes;

        for (auto& comp : components) {
            absl::Time t_comp_setup_start = absl::Now();
            clearComponentSolverState();

            bool invalid_constraint = false;
            double log_rate_sum = 0.0;
            size_t positive_constraint_count = 0;
            for (uint64_t pid : comp.ports) {
                const Port* p = factory_graph.getPort(pid);
                if (!p) continue;
                if (!std::isfinite(p->user_constraint)) {
                    invalid_constraint = true;
                    break;
                }
                if (p->user_constraint > 0.0) {
                    log_rate_sum += std::log(p->user_constraint);
                    ++positive_constraint_count;
                }
            }
            if (!invalid_constraint) {
                for (uint64_t nid : comp.nodes) {
                    const Node* node = factory_graph.getNode(nid);
                    if (!node) continue;
                    if (!std::isfinite(node->machine_constraint)) {
                        invalid_constraint = true;
                        break;
                    }
                    if (node->machine_constraint > 0.0) {
                        uint64_t ref_pid = 0;
                        double g_ref = 0.0;
                        if (findNodeRefConstraintRate(factory_graph, *node, ref_pid, g_ref) && g_ref > 0.0) {
                            log_rate_sum += std::log(g_ref);
                            ++positive_constraint_count;
                        }
                    }
                }
            }

            if (!invalid_constraint) {
                if (positive_constraint_count > 0) {
                    const double scale = std::exp(log_rate_sum / static_cast<double>(positive_constraint_count));
                    if (std::isfinite(scale) && scale > 0.0) {
                        m_rateScale = scale;
                    }
                }
                computeComponentResourceScales(factory_graph, comp);
                createComponentVariables(factory_graph, comp);
                addComponentConstraints(factory_graph, comp);
            }
            absl::Time t_comp_setup_end = absl::Now();
            setup_ms += absl::ToDoubleMilliseconds(t_comp_setup_end - t_comp_setup_start);

            MPSolver::ResultStatus comp_mp_status = MPSolver::ABNORMAL;
            if (!invalid_constraint) {
                comp_mp_status = solveComponentLexicographic(factory_graph, comp);
            }
            absl::Time t_comp_solve_end = absl::Now();
            solve_ms += absl::ToDoubleMilliseconds(t_comp_solve_end - t_comp_setup_end);

            const SolverResultStatus comp_result = convertSolverStatus(comp_mp_status);
            if (comp_result == SolverResultStatus::SUCCESS) {
                updateComponentGraph(factory_graph, comp);
            } else {
                zeroComponentGraph(factory_graph, comp);
                failed_nodes.insert(comp.nodes.begin(), comp.nodes.end());
                if (statusSeverity(comp_result) > statusSeverity(overall_result)) {
                    overall_result = comp_result;
                }
                LOG(ERROR) << "Component solver failed with status: " << toString(comp_result);
            }
            absl::Time t_comp_update_end = absl::Now();
            update_ms += absl::ToDoubleMilliseconds(t_comp_update_end - t_comp_solve_end);
        }

        absl::Time t_metrics_start = absl::Now();
        evaluatePostSolveMetrics(factory_graph, failed_nodes);
        update_ms += absl::ToDoubleMilliseconds(absl::Now() - t_metrics_start);

        m_lastSolverStatus = toString(overall_result);
        const double total_ms = absl::ToDoubleMilliseconds(absl::Now() - t_start);
        m_lastSolveTime = total_ms;

        if (overall_result == SolverResultStatus::SUCCESS) {
            VLOG(1) << "Solver finished in " << total_ms << "ms";
        } else {
            LOG(WARNING) << "Solver failed to find optimal solution. Status: " << m_lastSolverStatus;
        }

        return {
            overall_result,
            total_ms,
            setup_ms,
            solve_ms,
            update_ms
        };
    } catch (const std::exception& e) {
        LOG(ERROR) << "Exception during solving: " << e.what();
        {
            FactorySolver::ErrorCallback cb;
            {
                std::lock_guard<std::mutex> lock(g_errorCallbackMutex);
                cb = g_errorCallback;
            }
            if (cb) {
                cb("Solver Error", "An error occurred during solving: " + std::string(e.what()));
            }
        }
        for (const auto& port : factory_graph.getPorts()) {
            if (Port* graph_port = factory_graph.getPort(port.id)) {
                graph_port->rate = 0.0;
                graph_port->excess_rate = 0.0;
            }
        }
        for (const auto& conn : factory_graph.getConnections()) {
            if (Connection* graph_conn = factory_graph.getConnection(conn.id)) {
                graph_conn->rate = 0.0;
            }
        }
        for (const auto& node : factory_graph.getNodes()) {
            if (Node* graph_node = factory_graph.getNode(node.id)) {
                graph_node->machine_count = 0.0;
                graph_node->crafts = 0.0;
            }
        }
        m_lastSolverStatus = toString(SolverResultStatus::ERROR_);
        const double total_ms = absl::ToDoubleMilliseconds(absl::Now() - t_start);
        m_lastSolveTime = total_ms;
        return {
            SolverResultStatus::ERROR_,
            total_ms,
            setup_ms,
            solve_ms,
            update_ms
        };
    }
}

void FactorySolver::createComponentVariables(const FactoryGraph& factory_graph, const ComponentData& comp) {
    m_portVariables.reserve(comp.ports.size());
    m_connectionVariables.reserve(comp.connections.size());

    for (uint64_t pid : comp.ports) {
        if (!factory_graph.getPort(pid)) continue;
        const std::string var_name = "Port_" + std::to_string(pid);
        MPVariable* var = m_solver->MakeNumVar(0.0, MPSolver::infinity(), var_name);
        m_portVariables[pid] = var;
    }

    for (uint64_t cid : comp.connections) {
        if (!factory_graph.getConnection(cid)) continue;
        const std::string var_name = "Conn_" + std::to_string(cid);
        MPVariable* var = m_solver->MakeNumVar(0.0, MPSolver::infinity(), var_name);
        m_connectionVariables[cid] = var;
    }
}

void FactorySolver::addComponentConstraints(const FactoryGraph& factory_graph, ComponentData& comp) {
    for (uint64_t nid : comp.nodes) {
        const Node* node = factory_graph.getNode(nid);
        if (!node) continue;
        addRecipeConstraints(factory_graph, *node);
    }

    // Add user-defined capacity/goal ceilings (all active numeric constraints enforce R'_p <= c / scale(p))
    for (uint64_t pid : comp.ports) {
        const Port* port = factory_graph.getPort(pid);
        if (!port || port->user_constraint < 0.0) {
            continue;
        }
        if (auto var_it = m_portVariables.find(pid); var_it != m_portVariables.end()) {
            const double scaled_ub = port->user_constraint / portScale(pid);
            var_it->second->SetUB(std::min(var_it->second->ub(), scaled_ub));
            auto& meta = m_portCapMeta[pid];
            meta.has_port_cap = true;
            meta.port_ub = scaled_ub;
            auto mode_it = comp.resolved_modes.find(pid);
            meta.port_mode = (mode_it != comp.resolved_modes.end()) ? mode_it->second : port->constraint_mode;
        }
    }

    // Add node machine-count ceilings (R'_{ref(n)} <= g_ref / scale(ref); includes machine_constraint == 0)
    for (uint64_t nid : comp.nodes) {
        const Node* node = factory_graph.getNode(nid);
        if (!node || node->machine_constraint < 0.0) {
            continue;
        }
        uint64_t ref_pid = 0;
        double g_ref = 0.0;
        if (!findNodeRefConstraintRate(factory_graph, *node, ref_pid, g_ref)) {
            continue;
        }
        if (auto var_it = m_portVariables.find(ref_pid); var_it != m_portVariables.end()) {
            const double scaled_ub = g_ref / portScale(ref_pid);
            var_it->second->SetUB(std::min(var_it->second->ub(), scaled_ub));
            auto& meta = m_portCapMeta[ref_pid];
            meta.has_machine_cap = true;
            meta.machine_ub = scaled_ub;
            meta.machine_node_id = nid;
            auto mode_it = comp.resolved_node_modes.find(nid);
            meta.machine_mode = (mode_it != comp.resolved_node_modes.end()) ? mode_it->second : node->machine_constraint_mode;
        }
    }

    addConnectionConstraints(factory_graph, comp);
}

void FactorySolver::addRecipeConstraints(const FactoryGraph& factory_graph, const Node& node) {
    const gamedata::NodeEval* eval = factory_graph.getNodeEval(node.id);
    uint64_t ref_port_id = 0;
    double a_ref = 0.0;
    const bool has_valid_eval = eval &&
                                (eval->status != gamedata::EvalStatus::ERROR) &&
                                std::isfinite(eval->craft_time_s) &&
                                (eval->craft_time_s > 0.0) &&
                                findReferencePort(factory_graph, node, ref_port_id, a_ref);

    if (!has_valid_eval) {
        for (uint64_t pid : node.input_ports) {
            if (auto it = m_portVariables.find(pid); it != m_portVariables.end()) {
                it->second->SetUB(0.0);
                auto* c = m_solver->MakeRowConstraint(0.0, 0.0);
                c->SetCoefficient(it->second, 1.0);
                m_constraints.push_back(c);
            }
        }
        for (uint64_t pid : node.output_ports) {
            if (auto it = m_portVariables.find(pid); it != m_portVariables.end()) {
                it->second->SetUB(0.0);
                auto* c = m_solver->MakeRowConstraint(0.0, 0.0);
                c->SetCoefficient(it->second, 1.0);
                m_constraints.push_back(c);
            }
        }
        return;
    }

    auto ref_var_it = m_portVariables.find(ref_port_id);
    if (ref_var_it == m_portVariables.end()) {
        return;
    }
    MPVariable* ref_var = ref_var_it->second;
    const double s_ref = portScale(ref_port_id);

    auto addPortRatio = [&](uint64_t pid) {
        if (pid == ref_port_id) return;
        const Port* p = factory_graph.getPort(pid);
        if (!p || !p->active) return;
        auto var_it = m_portVariables.find(pid);
        if (var_it == m_portVariables.end()) return;

        // (a_ref * s_p / scale) * R'_p - (a_p * s_ref / scale) * R'_ref = 0
        const double s_p = portScale(pid);
        const double c_p = a_ref * s_p;
        const double c_ref = p->amount_per_craft * s_ref;
        const double coeff_scale = std::max(c_p, c_ref);
        if (coeff_scale <= 0.0 || !std::isfinite(coeff_scale)) return;
        MPConstraint* constraint = m_solver->MakeRowConstraint(0.0, 0.0);
        constraint->SetCoefficient(var_it->second, c_p / coeff_scale);
        constraint->SetCoefficient(ref_var, -c_ref / coeff_scale);
        m_constraints.push_back(constraint);
    };

    for (uint64_t pid : node.input_ports) addPortRatio(pid);
    for (uint64_t pid : node.output_ports) addPortRatio(pid);
}

void FactorySolver::addConnectionConstraints(const FactoryGraph& factory_graph, ComponentData& comp) {
    // Outgoing connections per output port: R_p = sum(F_c) + E_p
    for (const auto& [port_id, conn_ids] : comp.port_outgoing) {
        MPVariable* excess = m_solver->MakeNumVar(0.0, MPSolver::infinity(), "Excess_" + std::to_string(port_id));
        m_excessVariables[port_id] = excess;

        // No-Overflow Rules: E_p = 0 on all wired output ports in no_overflow_ports
        // (push-driven paths Z_K, nodes outside T_K, and intermediate T_K ports that cannot shed excess).
        if (comp.no_overflow_ports.count(port_id) > 0) {
            excess->SetUB(0.0);
        }

        auto* constraint = m_solver->MakeRowConstraint(0.0, 0.0);
        constraint->SetCoefficient(m_portVariables.at(port_id), 1.0);
        constraint->SetCoefficient(excess, -1.0);

        for (uint64_t conn_id : conn_ids) {
            constraint->SetCoefficient(m_connectionVariables.at(conn_id), -1.0);
        }
        m_constraints.push_back(constraint);

        // Stage 2c & Stage 4 splitter classification (balance variables deferred until their respective stages
        // so lo <= F_c rows cannot make zero-flow branches basic during Stages 1-3).
        if (conn_ids.size() >= 2) {
            std::vector<uint64_t> sink_conns;
            std::vector<uint64_t> non_sink_conns;
            std::vector<uint64_t> non_sink_non_target_conns;
            for (uint64_t conn_id : conn_ids) {
                const Connection* conn = factory_graph.getConnection(conn_id);
                const Port* to_p = conn ? factory_graph.getPort(conn->to_port) : nullptr;
                if (to_p && comp.sink_dedicated_nodes.count(to_p->node_id)) {
                    sink_conns.push_back(conn_id);
                } else {
                    non_sink_conns.push_back(conn_id);
                    if (!to_p || !comp.target_serving_nodes.count(to_p->node_id)) {
                        non_sink_non_target_conns.push_back(conn_id);
                    }
                }
            }
            if (!sink_conns.empty() && !non_sink_conns.empty()) {
                comp.mixed_splitter_sink_conns.insert(
                    comp.mixed_splitter_sink_conns.end(), sink_conns.begin(), sink_conns.end());
            }
            if (non_sink_non_target_conns.size() >= 2) {
                comp.non_sink_splitters.emplace_back(port_id, std::move(non_sink_non_target_conns));
            }
            comp.all_balances.emplace_back(port_id, conn_ids);
        }
    }

    // Incoming connections per input port: R_p = sum(F_c)
    for (const auto& [port_id, conn_ids] : comp.port_incoming) {
        auto* constraint = m_solver->MakeRowConstraint(0.0, 0.0);
        constraint->SetCoefficient(m_portVariables.at(port_id), -1.0);

        for (uint64_t conn_id : conn_ids) {
            constraint->SetCoefficient(m_connectionVariables.at(conn_id), 1.0);
        }
        m_constraints.push_back(constraint);
        if (conn_ids.size() >= 2) {
            comp.all_balances.emplace_back(port_id, conn_ids);
        }
    }
}

FactorySolver::Terms FactorySolver::buildMachineActivityTerms(
    const FactoryGraph& factory_graph,
    const std::vector<uint64_t>& candidate_nodes) const {
    Terms terms;

    for (uint64_t nid : candidate_nodes) {
        const Node* node = factory_graph.getNode(nid);
        if (!node || node->isVirtualTerminal()) continue;
        const gamedata::NodeEval* eval = factory_graph.getNodeEval(nid);
        if (!eval || eval->status == gamedata::EvalStatus::ERROR ||
            !std::isfinite(eval->craft_time_s) || eval->craft_time_s <= 0.0) {
            continue;
        }

        uint64_t ref_port_id = 0;
        double a_ref = 0.0;
        if (!findReferencePort(factory_graph, *node, ref_port_id, a_ref) || a_ref <= 0.0) {
            continue;
        }

        auto var_it = m_portVariables.find(ref_port_id);
        if (var_it == m_portVariables.end()) continue;

        const double w_n = (eval->craft_time_s / a_ref) * portScale(ref_port_id);
        if (w_n > 0.0 && std::isfinite(w_n)) {
            terms.emplace_back(var_it->second, w_n);
        }
    }

    return terms;
}

operations_research::MPSolver::ResultStatus FactorySolver::solveCurrentModel(
    const bool allow_unbounded_retry,
    const bool allow_feas_tol_relax) {
    if (m_relaxedFeasTol) {
        m_solver->SetSolverSpecificParametersAsString("preprocessor_zero_tolerance: 1e-14");
        m_relaxedFeasTol = false;
    }
    MPSolver::ResultStatus status = m_solver->Solve();
    if (status == MPSolver::OPTIMAL ||
        (status == MPSolver::UNBOUNDED && !allow_unbounded_retry)) {
        return status;
    }
    if (m_problemType == MPSolver::GLOP_LINEAR_PROGRAMMING &&
        (status == MPSolver::ABNORMAL || status == MPSolver::INFEASIBLE ||
         (allow_unbounded_retry && status == MPSolver::UNBOUNDED))) {
        const MPSolver::ResultStatus initialStatus = status;
        // Fallback 1: solve from scratch without incremental warm-start basis to clear accumulated basis drift.
        MPSolverParameters scratch_params;
        scratch_params.SetIntegerParam(
            MPSolverParameters::INCREMENTALITY,
            MPSolverParameters::INCREMENTALITY_OFF);
        status = m_solver->Solve(scratch_params);
        if (status == MPSolver::OPTIMAL) {
            VLOG(1) << "GLOP recovered from status " << static_cast<int>(initialStatus)
                    << " using fresh basis (INCREMENTALITY_OFF).";
            return status;
        }
        // Fallback 2: bypass GLOP presolve and solve from scratch directly with simplex.
        scratch_params.SetIntegerParam(
            MPSolverParameters::PRESOLVE,
            MPSolverParameters::PRESOLVE_OFF);
        status = m_solver->Solve(scratch_params);
        if (status == MPSolver::OPTIMAL) {
            VLOG(1) << "GLOP recovered from status " << static_cast<int>(initialStatus)
                    << " using fresh basis with PRESOLVE_OFF.";
            return status;
        }
        // Fallback 3: primal simplex without presolve (avoids dual simplex instability on extreme ratio ranges).
        scratch_params.SetIntegerParam(
            MPSolverParameters::LP_ALGORITHM,
            MPSolverParameters::PRIMAL);
        status = m_solver->Solve(scratch_params);
        if (status == MPSolver::OPTIMAL) {
            VLOG(1) << "GLOP recovered from status " << static_cast<int>(initialStatus)
                    << " using PRIMAL simplex with PRESOLVE_OFF.";
            return status;
        }
        // Fallback 4: disable internal GLOP scaling (model is already per-resource scaled).
        // Bound runtime so degenerate unscaled simplex pivots cannot stall interactive solving.
        m_solver->SetTimeLimit(absl::Milliseconds(1500));
        MPSolverParameters no_scale_params;
        no_scale_params.SetIntegerParam(
            MPSolverParameters::INCREMENTALITY,
            MPSolverParameters::INCREMENTALITY_OFF);
        no_scale_params.SetIntegerParam(
            MPSolverParameters::PRESOLVE,
            MPSolverParameters::PRESOLVE_OFF);
        no_scale_params.SetIntegerParam(
            MPSolverParameters::SCALING,
            MPSolverParameters::SCALING_OFF);
        status = m_solver->Solve(no_scale_params);
        if (status == MPSolver::OPTIMAL) {
            m_solver->SetTimeLimit(absl::ZeroDuration());
            VLOG(1) << "GLOP recovered from status " << static_cast<int>(initialStatus)
                    << " using SCALING_OFF + PRESOLVE_OFF.";
            return status;
        }
        no_scale_params.SetIntegerParam(
            MPSolverParameters::LP_ALGORITHM,
            MPSolverParameters::PRIMAL);
        status = m_solver->Solve(no_scale_params);
        m_solver->SetTimeLimit(absl::ZeroDuration());
        if (status == MPSolver::OPTIMAL) {
            VLOG(1) << "GLOP recovered from status " << static_cast<int>(initialStatus)
                    << " using PRIMAL + SCALING_OFF + PRESOLVE_OFF.";
            return status;
        }
        // Fallback 5: for giant multi-order-of-magnitude graphs where GLOP reaches an
        // optimal basis whose absolute residual is ~2e-6..1e-5 (just above default 1e-6),
        // retry once with solution_feasibility_tolerance: 1e-4. Defer restoring defaults
        // until the start of the next solveCurrentModel() call so MPSolver sync_status_
        // stays valid while callers read solution_value().
        if (status == MPSolver::ABNORMAL ||
            (allow_feas_tol_relax && status == MPSolver::INFEASIBLE)) {
            m_solver->SetSolverSpecificParametersAsString(
                "preprocessor_zero_tolerance: 1e-14\n"
                "solution_feasibility_tolerance: 1e-4\n");
            m_relaxedFeasTol = true;
            status = m_solver->Solve(scratch_params);
            if (status != MPSolver::OPTIMAL) {
                m_solver->SetTimeLimit(absl::Milliseconds(1500));
                status = m_solver->Solve(no_scale_params);
                m_solver->SetTimeLimit(absl::ZeroDuration());
            }
            if (status == MPSolver::OPTIMAL) {
                VLOG(1) << "GLOP recovered from status " << static_cast<int>(initialStatus)
                        << " using solution_feasibility_tolerance=1e-4.";
            }
        }
    }
    return status;
}

operations_research::MPSolver::ResultStatus FactorySolver::solveComponentLexicographic(
    const FactoryGraph& factory_graph, const ComponentData& comp) {
    // Stage 1: Max-Min Water-Filling on Active Goals (G_K: port goals + node machine-count goals)
    std::vector<size_t> active_goal_indices;
    active_goal_indices.reserve(comp.active_goals.size());
    for (size_t idx = 0; idx < comp.active_goals.size(); ++idx) {
        const ActiveGoal& g = comp.active_goals[idx];
        if (g.goal_rate > 0.0 && m_portVariables.count(g.var_port_id) > 0) {
            active_goal_indices.push_back(idx);
        }
    }

    std::vector<Stage1LockedGoalLb> stage1_locked_lbs;
    auto lockStage1GoalLb = [&](MPVariable* var, double goal, double new_lb) {
        if (!var) return;
        const double clamped = std::max(var->lb(), std::min(var->ub(), std::max(0.0, new_lb)));
        if (clamped > var->lb()) {
            stage1_locked_lbs.push_back(Stage1LockedGoalLb{var, goal, var->lb()});
            var->SetLB(clamped);
        }
    };

    bool has_verified_snapshot = false;
    auto captureVerifiedSolution = [&]() {
        m_cachedPortRates.clear();
        m_cachedExcessRates.clear();
        m_cachedConnRates.clear();
        for (const auto& [pid, var] : m_portVariables) {
            m_cachedPortRates[pid] = solutionValue(var, portScale(pid));
        }
        for (const auto& [pid, var] : m_excessVariables) {
            m_cachedExcessRates[pid] = solutionValue(var, portScale(pid));
        }
        for (const auto& [cid, var] : m_connectionVariables) {
            m_cachedConnRates[cid] = solutionValue(var, connScale(cid));
        }
        has_verified_snapshot = true;
    };

    if (!active_goal_indices.empty()) {
        double log_goal_sum = 0.0;
        size_t scaled_goal_count = 0;
        for (size_t idx : active_goal_indices) {
            const auto& g = comp.active_goals[idx];
            const double scaled_goal = g.goal_rate / portScale(g.var_port_id);
            if (scaled_goal > 0.0 && std::isfinite(scaled_goal)) {
                log_goal_sum += std::log(scaled_goal);
                ++scaled_goal_count;
            }
        }
        double s_scale = scaled_goal_count > 0
            ? std::exp(log_goal_sum / static_cast<double>(scaled_goal_count))
            : 1.0;
        if (!std::isfinite(s_scale) || s_scale <= 0.0) {
            s_scale = 1.0;
        }

        MPVariable* S = m_solver->MakeNumVar(0.0, s_scale, "Saturation");
        std::vector<MPConstraint*> s_constraints(comp.active_goals.size(), nullptr);

        for (size_t idx : active_goal_indices) {
            const ActiveGoal& g = comp.active_goals[idx];
            auto var_it = m_portVariables.find(g.var_port_id);
            if (var_it == m_portVariables.end()) continue;
            const double goal = g.goal_rate / portScale(g.var_port_id);
            const double s_ratio = goal / s_scale;
            const double row_scale = std::max(1.0, s_ratio);
            auto* c = m_solver->MakeRowConstraint(0.0, MPSolver::infinity());
            c->SetCoefficient(var_it->second, 1.0 / row_scale);
            c->SetCoefficient(S, -s_ratio / row_scale);
            s_constraints[idx] = c;
        }

        while (!active_goal_indices.empty()) {
            operations_research::MPObjective* obj = m_solver->MutableObjective();
            obj->Clear();
            obj->SetCoefficient(S, 1.0);
            obj->SetOptimizationDirection(true);

            const auto s_status = solveCurrentModel();
            if (s_status != MPSolver::OPTIMAL) {
                return s_status;
            }
            storeSolution();
            captureVerifiedSolution();

            const double s_val = std::clamp(S->solution_value() / s_scale, 0.0, 1.0);
            constexpr double kFullSatTol = 1e-12;
            bool all_saturated = (s_val >= 1.0 - kFullSatTol);
            if (all_saturated) {
                for (size_t idx : active_goal_indices) {
                    const auto& g = comp.active_goals[idx];
                    const double goal = g.goal_rate / portScale(g.var_port_id);
                    if ((1.0 - s_val) * goal > kFullSatTol) {
                        all_saturated = false;
                        break;
                    }
                }
            }
            if (all_saturated) {
                for (size_t idx : active_goal_indices) {
                    const ActiveGoal& g = comp.active_goals[idx];
                    auto var_it = m_portVariables.find(g.var_port_id);
                    if (var_it == m_portVariables.end()) continue;
                    const double goal = g.goal_rate / portScale(g.var_port_id);
                    const double locked_val = std::max(0.0, goal - 1e-11 * std::max(1.0, goal));
                    lockStage1GoalLb(var_it->second, goal, locked_val);
                }
                break;
            }
            if (active_goal_indices.size() == 1) {
                const ActiveGoal& g = comp.active_goals[active_goal_indices[0]];
                if (s_val < 1.0 - 1e-6) {
                    recordGoalBottleneckCauses(factory_graph, comp, g);
                }
                if (auto var_it = m_portVariables.find(g.var_port_id); var_it != m_portVariables.end()) {
                    const double goal = g.goal_rate / portScale(g.var_port_id);
                    if (goal > 0.0) {
                        fixStage1OptimalFaceZeros(s_scale / goal);
                    }
                    const double target_val = goal * s_val;
                    const double locked_val = target_val - stage1LockTolerance(target_val);
                    lockStage1GoalLb(var_it->second, goal, locked_val);
                }
                break;
            }

            const double old_lb = S->lb();
            S->SetLB(std::max(old_lb, std::max(0.0, (s_val - kStage1SaturationTolerance) * s_scale)));

            obj->Clear();
            for (size_t idx : active_goal_indices) {
                const ActiveGoal& g = comp.active_goals[idx];
                auto var_it = m_portVariables.find(g.var_port_id);
                if (var_it != m_portVariables.end()) {
                    obj->SetCoefficient(var_it->second, obj->GetCoefficient(var_it->second) + 1.0);
                }
            }
            obj->SetOptimizationDirection(true);
            const auto sum_status = solveCurrentModel();
            if (sum_status != MPSolver::OPTIMAL) {
                return sum_status;
            }
            storeSolution();
            captureVerifiedSolution();

            std::vector<size_t> next_active;
            std::vector<size_t> suspects;
            for (size_t idx : active_goal_indices) {
                const ActiveGoal& g = comp.active_goals[idx];
                auto var_it = m_portVariables.find(g.var_port_id);
                if (var_it == m_portVariables.end()) continue;

                const double goal = g.goal_rate / portScale(g.var_port_id);
                const double r_val = var_it->second->solution_value();
                const double grow_eps = stage1GrowEpsilon(goal);

                if (r_val > goal * s_val + grow_eps) {
                    next_active.push_back(idx);
                } else {
                    suspects.push_back(idx);
                }
            }

            for (size_t idx : suspects) {
                const ActiveGoal& g = comp.active_goals[idx];
                auto var_it = m_portVariables.find(g.var_port_id);
                if (var_it == m_portVariables.end()) continue;

                const double goal = g.goal_rate / portScale(g.var_port_id);
                const double grow_eps = stage1GrowEpsilon(goal);
                auto* R_i = var_it->second;

                obj->Clear();
                obj->SetCoefficient(R_i, 1.0);
                obj->SetOptimizationDirection(true);

                bool can_grow = false;
                const auto test_status = solveCurrentModel();
                if (test_status == MPSolver::OPTIMAL) {
                    storeSolution();
                    captureVerifiedSolution();
                    const double test_r_val = R_i->solution_value();
                    if (test_r_val > goal * s_val + grow_eps) {
                        can_grow = true;
                    }
                } else if (test_status != MPSolver::FEASIBLE) {
                    return test_status;
                }

                if (!can_grow) {
                    if (s_val < 1.0 - 1e-6) {
                        recordGoalBottleneckCauses(factory_graph, comp, g);
                    }
                    if (test_status == MPSolver::OPTIMAL) {
                        fixStage1OptimalFaceZeros(1.0);
                    }
                    const double locked_val = goal * s_val;
                    R_i->SetLB(std::max(R_i->lb(), std::max(0.0, locked_val - stage1LockTolerance(locked_val))));

                    if (MPConstraint* c = s_constraints[idx]) {
                        c->SetBounds(-MPSolver::infinity(), MPSolver::infinity());
                        c->SetCoefficient(R_i, 0.0);
                        c->SetCoefficient(S, 0.0);
                    }
                } else {
                    next_active.push_back(idx);
                }
            }

            if (next_active.size() == active_goal_indices.size()) {
                for (size_t idx : active_goal_indices) {
                    const ActiveGoal& g = comp.active_goals[idx];
                    if (s_val < 1.0 - 1e-6) {
                        recordGoalBottleneckCauses(factory_graph, comp, g);
                    }
                }
                S->SetLB(old_lb);
                for (size_t idx : active_goal_indices) {
                    const ActiveGoal& g = comp.active_goals[idx];
                    auto var_it = m_portVariables.find(g.var_port_id);
                    if (var_it == m_portVariables.end()) continue;
                    const double locked_val = (g.goal_rate / portScale(g.var_port_id)) * s_val;
                    var_it->second->SetLB(
                        std::max(var_it->second->lb(), std::max(0.0, locked_val - stage1LockTolerance(locked_val))));
                }
                break;
            }
            S->SetLB(old_lb);
            active_goal_indices = std::move(next_active);
        }

        // Decouple all remaining S constraints so S is inert in subsequent stages
        for (size_t idx = 0; idx < s_constraints.size(); ++idx) {
            if (MPConstraint* c = s_constraints[idx]) {
                c->SetBounds(-MPSolver::infinity(), MPSolver::infinity());
                if (auto var_it = m_portVariables.find(comp.active_goals[idx].var_port_id);
                    var_it != m_portVariables.end()) {
                    c->SetCoefficient(var_it->second, 0.0);
                }
                c->SetCoefficient(S, 0.0);
            }
        }
    }

    bool has_solved = !active_goal_indices.empty() || !comp.active_goals.empty();
    int stage_step = 1;
    std::vector<LockedStageRow> locked_rows;
    std::vector<LockedZeroVar> locked_zeros;

    auto relaxLockedRows = [&]() {
        for (const auto& lr : locked_rows) {
            if (!lr.constraint) continue;
            const double relaxed_tol = std::max(1e-8, 1e-5 * std::abs(lr.scaled_obj));
            if (lr.maximize) {
                lr.constraint->SetLB(lr.scaled_obj - relaxed_tol);
            } else {
                lr.constraint->SetUB(lr.scaled_obj + relaxed_tol);
            }
        }
    };

    auto relaxLockedZerosAndStage1 = [&]() {
        for (const auto& lz : locked_zeros) {
            if (lz.var && lz.prev_ub > lz.var->ub()) {
                lz.var->SetUB(lz.prev_ub);
            }
        }
        locked_zeros.clear();
        for (const auto& s1 : stage1_locked_lbs) {
            if (!s1.var) continue;
            const double cur_lb = s1.var->lb();
            const double slack = std::max(1e-9, 1e-6 * std::max(1.0, s1.goal));
            const double relaxed_lb = std::max(s1.prev_lb, cur_lb - slack);
            if (relaxed_lb < cur_lb) {
                s1.var->SetLB(relaxed_lb);
            }
        }
    };

    auto buildClampedBalanceTerms = [](const std::vector<std::tuple<MPVariable*, MPVariable*, double>>& vars) {
        Terms terms;
        terms.reserve(vars.size() * 2);
        double max_s = 0.0;
        for (const auto& [hi, lo, s] : vars) {
            if (std::isfinite(s) && s > 0.0) {
                max_s = std::max(max_s, s);
            }
        }
        // Keep physical balance weights exact across normal spans (<= 1e6), while preventing
        // extreme multi-order-of-magnitude graphs (e.g. 1e10 EU/t vs 1e-4/s catalysts) from
        // underflowing small-resource balance coefficients below GLOP's dual tolerance.
        const double min_s_floor = (max_s > 0.0) ? (max_s * 1e-6) : 0.0;
        for (const auto& [hi, lo, s] : vars) {
            const double w = (min_s_floor > 0.0) ? std::max(s, min_s_floor) : s;
            terms.emplace_back(hi, w);
            terms.emplace_back(lo, -w);
        }
        return terms;
    };

    auto runMinimizeAndLock = [&](const Terms& terms, const char* stageName, bool optionalTieBreak = false) -> MPSolver::ResultStatus {
        if (terms.empty()) {
            return MPSolver::OPTIMAL;
        }
        double obj_val = 0.0;
        auto status = solveStage(terms, /*maximize=*/false, obj_val);
        if (status != MPSolver::OPTIMAL && !locked_rows.empty()) {
            relaxLockedRows();
            status = solveStage(terms, /*maximize=*/false, obj_val, /*allow_feas_tol_relax=*/has_verified_snapshot);
        }
        if (status != MPSolver::OPTIMAL && (!locked_zeros.empty() || !stage1_locked_lbs.empty())) {
            relaxLockedRows();
            relaxLockedZerosAndStage1();
            status = solveStage(terms, /*maximize=*/false, obj_val, /*allow_feas_tol_relax=*/has_verified_snapshot);
        }
        if (status != MPSolver::OPTIMAL && has_verified_snapshot && !m_relaxedFeasTol) {
            status = solveStage(terms, /*maximize=*/false, obj_val, /*allow_feas_tol_relax=*/true);
        }
        if (status == MPSolver::OPTIMAL) {
            has_solved = true;
            // Capture verified rates BEFORE lockStage() modifies m_solver (sync_status_ = 0)
            // so optional tie-break fallbacks never read from an unsynced model.
            captureVerifiedSolution();
            m_useCachedFallbackSolution = false;
            lockStage(terms, /*maximize=*/false, obj_val, stage_step++, &locked_rows, &locked_zeros);
            return status;
        }
        VLOG(1) << "FactorySolver: stage '" << stageName << "' failed with status="
                << static_cast<int>(status) << " (terms=" << terms.size() << ")";
        if (has_verified_snapshot) {
            VLOG(1) << "FactorySolver: keeping verified prior-stage optimal solution after "
                    << (optionalTieBreak ? "optional tie-break '" : "refinement stage '")
                    << stageName << "' numerical failure.";
            m_useCachedFallbackSolution = true;
            return MPSolver::OPTIMAL;
        }
        has_solved = true;
        return status;
    };

    // Stage 2a: Maximal Wired Consumption (Minimal Unconsumed Excess E_p)
    if (!m_excessVariables.empty()) {
        Terms stage2a_terms;
        std::map<uint64_t, MPVariable*> ordered_excess(m_excessVariables.begin(), m_excessVariables.end());
        stage2a_terms.reserve(ordered_excess.size());
        double max_es = 0.0;
        for (const auto& [pid, excess_var] : ordered_excess) {
            if (excess_var->ub() > 0.0) {
                const double s = portScale(pid);
                if (std::isfinite(s) && s > 0.0) max_es = std::max(max_es, s);
            }
        }
        const double min_es_floor = (max_es > 0.0) ? (max_es * 1e-6) : 0.0;
        for (const auto& [pid, excess_var] : ordered_excess) {
            if (excess_var->ub() > 0.0) {
                const double s = portScale(pid);
                stage2a_terms.emplace_back(excess_var, (min_es_floor > 0.0) ? std::max(s, min_es_floor) : s);
            }
        }
        const auto status = runMinimizeAndLock(stage2a_terms, "2a_excess");
        if (status != MPSolver::OPTIMAL) return status;
    }

    // Stage 2b: Minimal Target-Serving Machine Activity (T_K)
    if (!comp.target_serving_nodes.empty()) {
        std::vector<uint64_t> t_nodes;
        t_nodes.reserve(comp.target_serving_nodes.size());
        for (uint64_t nid : comp.nodes) {
            if (comp.target_serving_nodes.count(nid)) {
                t_nodes.push_back(nid);
            }
        }
        const Terms stage2b_terms = buildMachineActivityTerms(factory_graph, t_nodes);
        const auto status = runMinimizeAndLock(stage2b_terms, "2b_target_machines");
        if (status != MPSolver::OPTIMAL) return status;
    }

    // Stage 2c.1: Mixed-Splitter Sink-Branch Minimization
    if (!comp.mixed_splitter_sink_conns.empty()) {
        Terms stage2c1_terms;
        stage2c1_terms.reserve(comp.mixed_splitter_sink_conns.size());
        for (uint64_t cid : comp.mixed_splitter_sink_conns) {
            if (auto it = m_connectionVariables.find(cid); it != m_connectionVariables.end()) {
                stage2c1_terms.emplace_back(it->second, connScale(cid));
            }
        }
        const auto status = runMinimizeAndLock(stage2c1_terms, "2c1_sink_branch");
        if (status != MPSolver::OPTIMAL) return status;
    }

    auto addBalanceGroup = [&](const std::string& prefix,
                               const std::vector<std::pair<uint64_t, std::vector<uint64_t>>>& groups,
                               std::vector<std::tuple<MPVariable*, MPVariable*, double>>& target_list) {
        for (const auto& [port_id, conn_ids] : groups) {
            if (conn_ids.size() < 2) continue;
            const std::string suffix = std::to_string(port_id);
            MPVariable* hi = m_solver->MakeNumVar(0.0, MPSolver::infinity(), prefix + "Max_" + suffix);
            MPVariable* lo = m_solver->MakeNumVar(0.0, MPSolver::infinity(), prefix + "Min_" + suffix);
            for (const uint64_t conn_id : conn_ids) {
                MPVariable* flow = m_connectionVariables.at(conn_id);

                MPConstraint* upper = m_solver->MakeRowConstraint(-MPSolver::infinity(), 0.0);
                upper->SetCoefficient(flow, 1.0);
                upper->SetCoefficient(hi, -1.0);
                m_constraints.push_back(upper);

                MPConstraint* lower = m_solver->MakeRowConstraint(-MPSolver::infinity(), 0.0);
                lower->SetCoefficient(lo, 1.0);
                lower->SetCoefficient(flow, -1.0);
                m_constraints.push_back(lower);
            }
            target_list.emplace_back(hi, lo, portScale(port_id));
        }
    };

    // Stage 2c.2: Non-Sink Splitter Fairness
    if (!comp.non_sink_splitters.empty()) {
        addBalanceGroup("NonSinkBalance", comp.non_sink_splitters, m_nonSinkBalanceVariables);
        const Terms stage2c2_terms = buildClampedBalanceTerms(m_nonSinkBalanceVariables);
        const auto status = runMinimizeAndLock(stage2c2_terms, "2c2_nonsink_balance", /*optionalTieBreak=*/true);
        if (status != MPSolver::OPTIMAL) return status;
    }

    // Stage 3a: Minimal Remaining Non-Sink Machine Activity (N_K \ (T_K U S+_K))
    {
        std::vector<uint64_t> residual_nodes;
        for (uint64_t nid : comp.nodes) {
            if (!comp.target_serving_nodes.count(nid) && !comp.sink_dedicated_nodes.count(nid)) {
                residual_nodes.push_back(nid);
            }
        }
        if (!residual_nodes.empty()) {
            const Terms stage3a_terms = buildMachineActivityTerms(factory_graph, residual_nodes);
            const auto status = runMinimizeAndLock(stage3a_terms, "3a_residual_machines");
            if (status != MPSolver::OPTIMAL) return status;
        }
    }

    // Stage 3b: Minimal Sink-Dedicated Port Flow (S+_K)
    if (!comp.sink_dedicated_nodes.empty()) {
        Terms stage3b_terms;
        for (uint64_t pid : comp.ports) {
            const Port* p = factory_graph.getPort(pid);
            if (p && comp.sink_dedicated_nodes.count(p->node_id)) {
                if (auto it = m_portVariables.find(pid); it != m_portVariables.end()) {
                    stage3b_terms.emplace_back(it->second, portScale(pid));
                }
            }
        }
        const auto status = runMinimizeAndLock(stage3b_terms, "3b_sink_flow");
        if (status != MPSolver::OPTIMAL) return status;
    }

    // Stage 4: Terminal Fair Branch Splitting across all splitters and mergers
    if (!comp.all_balances.empty()) {
        addBalanceGroup("Balance", comp.all_balances, m_balanceVariables);
    }
    const Terms stage4_terms = buildClampedBalanceTerms(m_balanceVariables);

    if (!stage4_terms.empty() || !has_solved) {
        double final_obj_val = 0.0;
        auto final_status = solveStage(stage4_terms, /*maximize=*/false, final_obj_val);
        if (final_status != MPSolver::OPTIMAL && !locked_rows.empty()) {
            relaxLockedRows();
            final_status = solveStage(stage4_terms, /*maximize=*/false, final_obj_val);
        }
        if (final_status != MPSolver::OPTIMAL) {
            VLOG(1) << "FactorySolver: stage '4_balance' failed with status="
                    << static_cast<int>(final_status) << " (terms=" << stage4_terms.size() << ")";
            if (has_verified_snapshot && !stage4_terms.empty()) {
                VLOG(1) << "FactorySolver: keeping verified prior-stage optimal solution after Stage 4 numerical failure.";
                m_useCachedFallbackSolution = true;
                return MPSolver::OPTIMAL;
            }
            return final_status;
        }
        m_useCachedFallbackSolution = false;
    } else if (has_verified_snapshot) {
        // Stage 4 was skipped because no splitters/mergers exist, while the last
        // runMinimizeAndLock() already modified m_solver via lockStage(); use its
        // verified pre-lock snapshot instead of reading from an unsynced solver.
        m_useCachedFallbackSolution = true;
    }
    return MPSolver::OPTIMAL;
}

operations_research::MPSolver::ResultStatus FactorySolver::solveStage(
    const Terms& terms, const bool maximize, double& objective_value,
    const bool allow_feas_tol_relax) {
    operations_research::MPObjective* objective = m_solver->MutableObjective();
    objective->Clear();
    double max_abs_coeff = 0.0;
    for (const auto& [var, coefficient] : terms) {
        if (var != nullptr && std::isfinite(coefficient)) {
            max_abs_coeff = std::max(max_abs_coeff, std::abs(coefficient));
        }
    }
    const double obj_scale = (max_abs_coeff > 0.0) ? max_abs_coeff : 1.0;
    for (const auto& [var, coefficient] : terms) {
        if (var != nullptr && std::isfinite(coefficient)) {
            objective->SetCoefficient(var, objective->GetCoefficient(var) + coefficient / obj_scale);
        }
    }
    objective->SetOptimizationDirection(maximize);

    // Every minimization stage in FactorySolver (2a, 2b, 2c, 3a, 3b, 4) is mathematically
    // bounded below by 0; allow GLOP fallback recovery on spurious UNBOUNDED numerical artifacts.
    const MPSolver::ResultStatus status = solveCurrentModel(
        /*allow_unbounded_retry=*/!maximize, allow_feas_tol_relax);
    if (status == MPSolver::OPTIMAL) {
        objective_value = objective->Value() * obj_scale;
        storeSolution();
    }
    return status;
}

void FactorySolver::lockStage(
    const Terms& terms,
    const bool maximize,
    const double objective_value,
    const int stage_step,
    std::vector<LockedStageRow>* out_locked_rows,
    std::vector<LockedZeroVar>* out_locked_zeros) {
    if (terms.empty()) {
        return;
    }
    auto fixVarZero = [&](MPVariable* var) {
        if (!var || var->ub() <= 0.0) return;
        if (out_locked_zeros != nullptr) {
            out_locked_zeros->push_back(LockedZeroVar{var, var->ub()});
        }
        var->SetUB(0.0);
    };
    double max_coeff = 0.0;
    for (const auto& [var, coefficient] : terms) {
        max_coeff = std::max(max_coeff, std::abs(coefficient));
    }
    const double row_scale = max_coeff > 0.0 ? max_coeff : 1.0;
    const double scaled_obj = objective_value / row_scale;

    // When minimizing a sum of strictly positive-weighted non-negative variables (e.g., Stage 2a excess,
    // Stage 2c.1 sink branches, Stage 3a/3b residual activity) achieves zero with every variable genuinely
    // non-basic at its lower bound (0), fix each variable to 0 directly so later stages cannot exploit
    // primal feasibility tolerance (1e-8) to leak spurious flow/excess. Never zero-lock a BASIC variable
    // carrying unavoidable trace flow/excess.
    if (!maximize && scaled_obj <= kScaledZeroEpsilon) {
        bool all_nonneg_at_zero = true;
        for (const auto& [var, coefficient] : terms) {
            if (coefficient <= 0.0 || var->lb() > 0.0 ||
                var->basis_status() != MPSolver::AT_LOWER_BOUND ||
                std::abs(var->solution_value()) > 1e-15) {
                all_nonneg_at_zero = false;
                break;
            }
        }
        if (all_nonneg_at_zero) {
            for (const auto& [var, coefficient] : terms) {
                fixVarZero(var);
            }
            return;
        }
    }

    // Exact optimal-face zero fixing via simplex reduced costs: on any minimization stage, a non-basic flow
    // variable at lb == 0 whose normalized reduced cost is strictly positive must be identically 0 across
    // the entire optimal face of this stage. (solveStage normalizes the objective by max_coeff, so
    // reduced_cost() is already in normalized [0, 1] scale.)
    if (!maximize && max_coeff > 0.0) {
        const double rc_tol = 1e-6;
        std::vector<MPVariable*> vars_to_fix;
        auto checkZeroByReducedCost = [&](MPVariable* var) {
            if (!var || var->lb() != 0.0 || var->ub() <= 0.0) return;
            if (var->basis_status() == MPSolver::AT_LOWER_BOUND &&
                std::abs(var->solution_value()) <= kScaledZeroEpsilon &&
                var->reduced_cost() > rc_tol) {
                vars_to_fix.push_back(var);
            }
        };
        for (const auto& [pid, var] : m_portVariables) checkZeroByReducedCost(var);
        for (const auto& [cid, var] : m_connectionVariables) checkZeroByReducedCost(var);
        for (const auto& [pid, var] : m_excessVariables) checkZeroByReducedCost(var);
        for (const auto& [hi, lo, s] : m_nonSinkBalanceVariables) checkZeroByReducedCost(hi);
        for (MPVariable* var : vars_to_fix) {
            fixVarZero(var);
        }
    }

    // Compute tolerance in row-normalized coordinates so large max_coeff values never crush
    // tolerance / row_scale below floating-point precision.
    const double scaled_tol = static_cast<double>(std::max(1, stage_step)) * lockTolerance(scaled_obj);
    if (terms.size() == 1 && terms[0].second > 0.0) {
        MPVariable* var = terms[0].first;
        if (maximize) {
            const double bound = scaled_obj - scaled_tol;
            var->SetLB(std::min(var->ub(), std::max(var->lb(), bound)));
        } else {
            const double bound = scaled_obj + scaled_tol;
            var->SetUB(std::max(var->lb(), std::min(var->ub(), bound)));
        }
        return;
    }
    MPConstraint* constraint = maximize
        ? m_solver->MakeRowConstraint(scaled_obj - scaled_tol, MPSolver::infinity())
        : m_solver->MakeRowConstraint(-MPSolver::infinity(), scaled_obj + scaled_tol);
    for (const auto& [var, coefficient] : terms) {
        constraint->SetCoefficient(var, constraint->GetCoefficient(var) + coefficient / row_scale);
    }
    m_constraints.push_back(constraint);
    if (out_locked_rows != nullptr) {
        out_locked_rows->push_back(LockedStageRow{constraint, scaled_obj, maximize});
    }
}

void FactorySolver::fixStage1OptimalFaceZeros(const double obj_scale) {
    if (!std::isfinite(obj_scale) || obj_scale <= 0.0) {
        return;
    }

    // Exact optimal-face zero fixing for Stage 1 maximization solves (maximize S on a single remaining
    // bottlenecked goal, or maximize R_i during individual suspect verification):
    // Under maximization, a non-basic variable at lb == 0 with strictly negative reduced cost cannot become
    // positive without strictly decreasing the bottlenecked goal. Pinning it to 0 prevents Stage 2b/3/4 from
    // spending Stage 1's lock-tolerance slack to leak phantom flow into strictly suboptimal branches (e.g.,
    // diverting PUSH supply into a less-efficient parallel branch to shave downstream machines), while leaving
    // zero-reduced-cost alternative optima (equal-efficiency parallel branches) completely free.
    double max_abs_rc = 0.0;
    auto scanMaxRc = [&](const MPVariable* var) {
        if (!var || var->basis_status() == MPSolver::BASIC) return;
        const double rc = var->reduced_cost();
        if (std::isfinite(rc)) {
            max_abs_rc = std::max(max_abs_rc, std::abs(rc));
        }
    };
    for (const auto& [pid, var] : m_portVariables) scanMaxRc(var);
    for (const auto& [cid, var] : m_connectionVariables) scanMaxRc(var);
    for (const auto& [pid, var] : m_excessVariables) scanMaxRc(var);

    if (max_abs_rc <= 1e-12 * obj_scale) {
        return;
    }

    const double rc_tol = std::max(1e-12 * obj_scale, 1e-7 * max_abs_rc);
    std::vector<MPVariable*> vars_to_fix;
    auto collectZeroByReducedCost = [&](MPVariable* var) {
        if (!var || var->lb() != 0.0 || var->ub() <= 0.0) return;
        if (var->basis_status() == MPSolver::AT_LOWER_BOUND &&
            std::abs(var->solution_value()) <= kScaledZeroEpsilon) {
            const double rc = var->reduced_cost();
            if (std::isfinite(rc) && rc < -rc_tol) {
                vars_to_fix.push_back(var);
            }
        }
    };
    for (const auto& [pid, var] : m_portVariables) collectZeroByReducedCost(var);
    for (const auto& [cid, var] : m_connectionVariables) collectZeroByReducedCost(var);
    for (const auto& [pid, var] : m_excessVariables) collectZeroByReducedCost(var);

    for (MPVariable* var : vars_to_fix) {
        var->SetUB(0.0);
    }
}

void FactorySolver::recordGoalBottleneckCauses(
    const FactoryGraph& factory_graph,
    const ComponentData& comp,
    const ActiveGoal& goal) {
    // Extract exact binding causes directly from GLOP's current Stage 1 optimal basis reduced costs
    // (maximizing S or maximizing R_i individually). Under maximization, a variable hitting its upper
    // bound or fixed at 0 has strictly positive reduced cost iff relaxing that bound increases the goal.
    auto isAtUpperBoundWithPositiveRc = [](const MPVariable* var) -> double {
        if (!var) return 0.0;
        const double ub = var->ub();
        if (!std::isfinite(ub) || ub >= MPSolver::infinity() * 0.5) return 0.0;
        const auto bs = var->basis_status();
        const bool fixedOrUb =
            (bs == MPSolver::AT_UPPER_BOUND) ||
            (bs == MPSolver::FIXED_VALUE) ||
            (bs == MPSolver::AT_LOWER_BOUND && var->lb() >= ub - 1e-12);
        if (!fixedOrUb) return 0.0;
        const double rc = var->reduced_cost();
        return (std::isfinite(rc) && rc > 0.0) ? rc : 0.0;
    };

    double max_rc = 0.0;
    for (uint64_t pid : comp.ports) {
        if (m_portCapMeta.count(pid)) {
            if (auto it = m_portVariables.find(pid); it != m_portVariables.end()) {
                max_rc = std::max(max_rc, isAtUpperBoundWithPositiveRc(it->second));
            }
        }
        if (comp.no_overflow_ports.count(pid)) {
            if (auto it = m_excessVariables.find(pid); it != m_excessVariables.end()) {
                if (it->second && it->second->ub() <= 0.0) {
                    max_rc = std::max(max_rc, isAtUpperBoundWithPositiveRc(it->second));
                }
            }
        }
    }

    const double rc_tol = (max_rc > 1e-11) ? std::max(1e-12, 1e-6 * max_rc) : 1e-11;

    std::vector<BottleneckCause> cap_causes;
    std::vector<BottleneckCause> no_overflow_causes;

    for (uint64_t pid : comp.ports) {
        auto meta_it = m_portCapMeta.find(pid);
        if (meta_it != m_portCapMeta.end()) {
            auto var_it = m_portVariables.find(pid);
            if (var_it != m_portVariables.end()) {
                const double rc = isAtUpperBoundWithPositiveRc(var_it->second);
                if (rc > rc_tol) {
                    const double ub = var_it->second->ub();
                    const double ub_tol = std::max(1e-12, 1e-7 * std::abs(ub));
                    const PortCapMeta& meta = meta_it->second;
                    const Port* p = factory_graph.getPort(pid);
                    const uint64_t owner_nid = p ? p->node_id : static_cast<uint64_t>(-1);

                    if (meta.has_port_cap && std::abs(meta.port_ub - ub) <= ub_tol) {
                        if (goal.is_node || goal.entity_id != pid) {
                            cap_causes.push_back(BottleneckCause{
                                BottleneckCauseKind::PortCap, owner_nid, pid, meta.port_mode});
                        }
                    }
                    if (meta.has_machine_cap && std::abs(meta.machine_ub - ub) <= ub_tol) {
                        if (!goal.is_node || goal.entity_id != meta.machine_node_id) {
                            cap_causes.push_back(BottleneckCause{
                                BottleneckCauseKind::MachineCap, meta.machine_node_id,
                                static_cast<uint64_t>(-1), meta.machine_mode});
                        }
                    }
                }
            }
        }

        if (comp.no_overflow_ports.count(pid)) {
            if (auto ex_it = m_excessVariables.find(pid); ex_it != m_excessVariables.end()) {
                if (ex_it->second && ex_it->second->ub() <= 0.0) {
                    const double rc = isAtUpperBoundWithPositiveRc(ex_it->second);
                    if (rc > rc_tol) {
                        const Port* p = factory_graph.getPort(pid);
                        const uint64_t owner_nid = p ? p->node_id : static_cast<uint64_t>(-1);
                        no_overflow_causes.push_back(BottleneckCause{
                            BottleneckCauseKind::NoOverflow, owner_nid, pid, ConstraintMode::PUSH});
                    }
                }
            }
        }
    }

    std::vector<BottleneckCause> causes = std::move(cap_causes);
    if (causes.empty()) {
        causes = std::move(no_overflow_causes);
    } else {
        // When explicit caps bind, also include any explicit PUSH no-overflow lock distinct from the goal itself
        // (e.g. a byproduct port with explicit PUSH preventing excess shedding), without spamming every wire in a PUSH chain.
        for (const BottleneckCause& nc : no_overflow_causes) {
            if (nc.port_id == goal.var_port_id) continue;
            const Port* p = factory_graph.getPort(nc.port_id);
            if (p && p->constraint_mode == ConstraintMode::PUSH) {
                causes.push_back(nc);
            }
        }
    }

    if (causes.empty()) {
        uint64_t goal_node_id = goal.is_node ? goal.entity_id : static_cast<uint64_t>(-1);
        if (!goal.is_node) {
            if (const Port* gp = factory_graph.getPort(goal.entity_id)) {
                goal_node_id = gp->node_id;
            }
        }
        causes.push_back(BottleneckCause{
            BottleneckCauseKind::ClosedCycleStarvation,
            goal_node_id,
            goal.is_node ? static_cast<uint64_t>(-1) : goal.entity_id,
            goal.mode
        });
    }

    if (goal.is_node) {
        m_nodeBottleneckCauses[goal.entity_id] = std::move(causes);
    } else {
        m_portBottleneckCauses[goal.entity_id] = std::move(causes);
    }
}

void FactorySolver::storeSolution() {
    const auto& variables = m_solver->variables();
    m_solution.assign(variables.size(), 0.0);
    for (const MPVariable* var : variables) {
        m_solution[var->index()] = var->solution_value();
    }
}

double FactorySolver::solutionValue(const MPVariable* var, const double scale) const {
    const int index = var->index();
    if (index < 0 || static_cast<size_t>(index) >= m_solution.size()) {
        return 0.0;
    }
    const double scaled = m_solution[index];
    if (std::abs(scaled) < kScaledZeroEpsilon) {
        return 0.0;
    }
    return cleanValue(scaled * scale);
}

void FactorySolver::updateComponentGraph(FactoryGraph& factory_graph, const ComponentData& comp) {
    for (uint64_t pid : comp.ports) {
        Port* graph_port = factory_graph.getPort(pid);
        if (!graph_port) continue;
        const double scale = portScale(pid);
        if (m_useCachedFallbackSolution) {
            auto it = m_cachedPortRates.find(pid);
            graph_port->rate = (it != m_cachedPortRates.end()) ? it->second : 0.0;
            auto eit = m_cachedExcessRates.find(pid);
            graph_port->excess_rate = (eit != m_cachedExcessRates.end()) ? eit->second : 0.0;
            continue;
        }
        if (auto var_it = m_portVariables.find(pid); var_it != m_portVariables.end()) {
            graph_port->rate = solutionValue(var_it->second, scale);
        } else {
            graph_port->rate = 0.0;
        }

        double excess = 0.0;
        if (const auto it = m_excessVariables.find(pid); it != m_excessVariables.end()) {
            excess = solutionValue(it->second, scale);
        }
        graph_port->excess_rate = excess;
    }

    for (uint64_t cid : comp.connections) {
        Connection* graph_conn = factory_graph.getConnection(cid);
        if (!graph_conn) continue;
        if (m_useCachedFallbackSolution) {
            auto it = m_cachedConnRates.find(cid);
            graph_conn->rate = (it != m_cachedConnRates.end()) ? it->second : 0.0;
            continue;
        }
        if (auto var_it = m_connectionVariables.find(cid); var_it != m_connectionVariables.end()) {
            graph_conn->rate = solutionValue(var_it->second, connScale(cid));
        } else {
            graph_conn->rate = 0.0;
        }
    }

    for (uint64_t nid : comp.nodes) {
        Node* node = factory_graph.getNode(nid);
        if (!node) continue;

        if (node->isVirtualTerminal()) {
            node->crafts = 0.0;
            node->machine_count = 0.0;
            continue;
        }

        const gamedata::NodeEval* eval = factory_graph.getNodeEval(nid);
        uint64_t ref_port_id = 0;
        double a_ref = 0.0;
        if (!eval || eval->status == gamedata::EvalStatus::ERROR ||
            !std::isfinite(eval->craft_time_s) || eval->craft_time_s <= 0.0 ||
            !findReferencePort(factory_graph, *node, ref_port_id, a_ref) || a_ref <= 0.0) {
            node->crafts = 0.0;
            node->machine_count = 0.0;
            continue;
        }

        const Port* ref_port = factory_graph.getPort(ref_port_id);
        const double r_ref = ref_port ? ref_port->rate : 0.0;
        // r_ref is already cleaned against kZeroEpsilon; preserve tiny crafts/s on high-parallel
        // recipes (e.g. a_ref = 1e11, r_ref = 10 -> crafts = 1e-10) so machine_count stays exact.
        const double raw_crafts = (r_ref > 0.0) ? (r_ref / a_ref) : 0.0;
        node->crafts = raw_crafts;
        node->machine_count = cleanValue(raw_crafts * eval->craft_time_s);
    }

    for (const ActiveGoal& goal : comp.active_goals) {
        if (goal.is_node) {
            const Node* graph_node = factory_graph.getNode(goal.entity_id);
            if (graph_node && graph_node->machine_constraint > 0.0) {
                const double ratio =
                    std::clamp(graph_node->machine_count / graph_node->machine_constraint, 0.0, 1.0);
                m_nodeGoalSaturations[goal.entity_id] = ratio;
                if (ratio >= 1.0 - 1e-6) {
                    m_nodeBottleneckCauses.erase(goal.entity_id);
                } else if (auto cit = m_nodeBottleneckCauses.find(goal.entity_id); cit != m_nodeBottleneckCauses.end()) {
                    for (const BottleneckCause& c : cit->second) {
                        if (c.kind == BottleneckCauseKind::PortCap) m_bindingCapPorts.insert(c.port_id);
                        else if (c.kind == BottleneckCauseKind::MachineCap) m_bindingCapNodes.insert(c.node_id);
                    }
                }
            }
        } else {
            const Port* graph_port = factory_graph.getPort(goal.entity_id);
            if (graph_port && graph_port->user_constraint > 0.0) {
                const double ratio =
                    std::clamp(graph_port->rate / graph_port->user_constraint, 0.0, 1.0);
                m_goalSaturations[goal.entity_id] = ratio;
                if (ratio >= 1.0 - 1e-6) {
                    m_portBottleneckCauses.erase(goal.entity_id);
                } else if (auto cit = m_portBottleneckCauses.find(goal.entity_id); cit != m_portBottleneckCauses.end()) {
                    for (const BottleneckCause& c : cit->second) {
                        if (c.kind == BottleneckCauseKind::PortCap) m_bindingCapPorts.insert(c.port_id);
                        else if (c.kind == BottleneckCauseKind::MachineCap) m_bindingCapNodes.insert(c.node_id);
                    }
                }
            }
        }
    }
}

void FactorySolver::zeroComponentGraph(FactoryGraph& factory_graph, const ComponentData& comp) {
    for (uint64_t pid : comp.ports) {
        if (Port* graph_port = factory_graph.getPort(pid)) {
            graph_port->rate = 0.0;
            graph_port->excess_rate = 0.0;
        }
    }
    for (uint64_t cid : comp.connections) {
        if (Connection* graph_conn = factory_graph.getConnection(cid)) {
            graph_conn->rate = 0.0;
        }
    }
    for (uint64_t nid : comp.nodes) {
        if (Node* graph_node = factory_graph.getNode(nid)) {
            graph_node->machine_count = 0.0;
            graph_node->crafts = 0.0;
        }
    }
}

FactorySolver::SolverResultStatus FactorySolver::convertSolverStatus(
    const operations_research::MPSolver::ResultStatus status) const {
    switch (status) {
        case operations_research::MPSolver::OPTIMAL:
            return SolverResultStatus::SUCCESS;
        case operations_research::MPSolver::INFEASIBLE:
            return SolverResultStatus::INFEASIBLE;
        case operations_research::MPSolver::UNBOUNDED:
            return SolverResultStatus::UNBOUNDED;
        default:
            return SolverResultStatus::ERROR_;
    }
}

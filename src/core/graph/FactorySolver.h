#ifndef FACTORYSOLVER_H
#define FACTORYSOLVER_H

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "Port.h"
#include "core/data/GameDataV4.h"
#include "core/data/NodeEvaluator.h"
#include "ortools/linear_solver/linear_solver.h"

class FactoryGraph;
struct Node;

/**
 * Models the factory graph as a Linear Program and solves it via Google OR-Tools (GLOP).
 *
 * Each weakly connected component K of the graph is analyzed and solved independently:
 *  - Pre-solve node formulas (NodeEvaluator::evaluateNode) determine active ports, port resources,
 *    effective amounts per craft, and effective craft time t'_n.
 *  - Port constraint modes (AUTO -> LIMIT, TARGET, or PUSH) and the sink-dedicated subgraph S+_K
 *    are resolved locally per component on active ports and OK wires.
 *  - Active goals G_K (active ports with user_constraint > 0 and resolved mode TARGET or PUSH) are
 *    satisfied via max-min water-filling.
 *  - Solved lexicographically in 4 stages per component:
 *      Stage 1:  Iterative max-min water-filling on active goals G_K.
 *      Stage 2a: Maximal wired consumption (minimal unconsumed excess E_p).
 *      Stage 2b: Minimal machine activity on target-serving subgraph T_K.
 *      Stage 2c: Mixed-splitter sink-branch minimization (2c.1) and non-sink splitter fairness (2c.2).
 *      Stage 3a: Minimal machine activity on remaining non-sink nodes N_K \ (T_K U S+_K).
 *      Stage 3b: Minimal port flow on sink-dedicated subgraph S+_K.
 *      Stage 4:  Terminal fair branch splitting across all splitters and mergers.
 *  - Post-solve node metrics and graph-level metric totals are evaluated after solving.
 *
 * See docs/solver.md for the full formulation.
 */
class FactorySolver {
public:
    enum class SolverResultStatus {
        SUCCESS,
        INFEASIBLE,
        UNBOUNDED,
        ERROR_
    };

    enum class ConstraintKind {
        LIMIT,  // Hard capacity ceiling: rate <= value
        TARGET, // Demand pull goal:      rate -> value (pulls from upstream)
        PUSH    // Supply push goal:      rate -> value (pushes into downstream)
    };

    enum class BottleneckCauseKind {
        PortCap,               // Binding LIMIT/TARGET/PUSH cap on a port
        MachineCap,            // Binding LIMIT/TARGET/PUSH machine-count cap on a node
        NoOverflow,            // Binding E_p = 0 lock on a wired output port
        ClosedCycleStarvation  // No finite caps bind; starved by a closed net-consuming cycle
    };

    struct BottleneckCause {
        BottleneckCauseKind kind = BottleneckCauseKind::PortCap;
        uint64_t node_id = static_cast<uint64_t>(-1);
        uint64_t port_id = static_cast<uint64_t>(-1); // Valid for PortCap and NoOverflow
        ConstraintMode mode = ConstraintMode::LIMIT;  // Resolved mode for PortCap / MachineCap

        bool operator==(const BottleneckCause&) const = default;
    };

    static std::string toString(SolverResultStatus status) {
        switch (status) {
            case SolverResultStatus::SUCCESS: return "SUCCESS";
            case SolverResultStatus::INFEASIBLE: return "INFEASIBLE";
            case SolverResultStatus::UNBOUNDED: return "UNBOUNDED";
            case SolverResultStatus::ERROR_: return "ERROR";
            default: return "UNKNOWN";
        }
    }

    struct SolverResult {
        SolverResultStatus status;
        double total_solve_time_ms;
        double setup_time_ms;
        double solve_time_ms;
        double update_factory_time_ms;
    };

    explicit FactorySolver(const std::string& solver_name = "GLOP");
    ~FactorySolver() = default;

    FactorySolver(FactorySolver&) = delete;
    FactorySolver& operator=(const FactorySolver&) = delete;

    FactorySolver(FactorySolver&&) = default;
    FactorySolver& operator=(FactorySolver&&) = default;

    using ErrorCallback = std::function<void(const std::string& title, const std::string& message)>;
    static void setErrorCallback(ErrorCallback cb);

    [[nodiscard]] SolverResult solve(FactoryGraph& factory_graph);

    /// How a user constraint on the given port is interpreted by the solver.
    static ConstraintKind classifyConstraint(const FactoryGraph& factory_graph, const Port& port);

    /// Resolves ConstraintMode (AUTO -> LIMIT, TARGET, or PUSH) for all active ports in the graph.
    static std::unordered_map<uint64_t, ConstraintMode> resolveConstraintModes(const FactoryGraph& factory_graph);

    /// Resolves ConstraintMode (AUTO -> LIMIT, TARGET, or PUSH) for all active nodes with machine constraints.
    static std::unordered_map<uint64_t, ConstraintMode> resolveNodeConstraintModes(const FactoryGraph& factory_graph);

    /// Resolved constraint mode for a port from the most recent solve() call.
    ConstraintMode getResolvedConstraintMode(uint64_t port_id) const;
    const std::unordered_map<uint64_t, ConstraintMode>& getResolvedConstraintModes() const {
        return m_resolvedModes;
    }

    /// Resolved constraint mode for a node's machine constraint from the most recent solve() call.
    ConstraintMode getResolvedNodeConstraintMode(uint64_t node_id) const;
    const std::unordered_map<uint64_t, ConstraintMode>& getResolvedNodeConstraintModes() const {
        return m_resolvedNodeModes;
    }

    /// Achieved saturation ratio R_p / g_p in [0.0, 1.0] for an active goal port from the most recent solve(),
    /// or -1.0 if the port is not an active goal.
    double getGoalSaturation(uint64_t port_id) const;
    const std::unordered_map<uint64_t, double>& getGoalSaturations() const {
        return m_goalSaturations;
    }

    /// True if port_id was an active goal in the last solve() and achieved < 100% of its goal rate.
    bool isGoalBottlenecked(uint64_t port_id) const;

    /// Achieved saturation ratio M_n / g_n in [0.0, 1.0] for an active node machine-count goal from the
    /// most recent solve(), or -1.0 if the node does not have an active machine-count goal.
    double getNodeGoalSaturation(uint64_t node_id) const;
    const std::unordered_map<uint64_t, double>& getNodeGoalSaturations() const {
        return m_nodeGoalSaturations;
    }

    /// True if node_id had an active machine-count goal in the last solve() and achieved < 100% of its goal.
    bool isNodeGoalBottlenecked(uint64_t node_id) const;

    /// Exact binding causes extracted from GLOP's Stage 1 optimal basis reduced costs for a bottlenecked port goal.
    const std::vector<BottleneckCause>& getPortBottleneckCauses(uint64_t port_id) const;

    /// Exact binding causes extracted from GLOP's Stage 1 optimal basis reduced costs for a bottlenecked machine goal.
    const std::vector<BottleneckCause>& getNodeBottleneckCauses(uint64_t node_id) const;

    /// True if port_id is a binding PortCap cause for at least one bottlenecked goal in the last solve().
    bool isPortBindingCap(uint64_t port_id) const;

    /// True if node_id's machine constraint is a binding MachineCap cause for at least one bottlenecked goal.
    bool isNodeMachineBindingCap(uint64_t node_id) const;

    const std::unordered_set<uint64_t>& getBindingCapPorts() const { return m_bindingCapPorts; }
    const std::unordered_set<uint64_t>& getBindingCapNodes() const { return m_bindingCapNodes; }

    /// Post-solve evaluated metrics for a node from the most recent solve() call, or nullptr if not available.
    const gamedata::NodeMetricsResult* getNodeMetrics(uint64_t node_id) const;
    const std::unordered_map<uint64_t, gamedata::NodeMetricsResult>& getAllNodeMetrics() const {
        return m_nodeMetrics;
    }

    /// Graph-level aggregated metric totals from the most recent solve() call.
    const std::vector<gamedata::MetricTotal>& getTotals() const {
        return m_totals;
    }

    double getLastSolveTime() const { return m_lastSolveTime; }
    std::string getLastSolverStatus() const { return m_lastSolverStatus; }

private:
    using Terms = std::vector<std::pair<operations_research::MPVariable*, double>>;

    struct ActiveGoal {
        bool is_node = false;
        uint64_t entity_id = 0;   // port_id when !is_node, node_id when is_node
        uint64_t var_port_id = 0; // LP variable port_id (port_id or ref_port_id)
        double goal_rate = 0.0;   // Canonical rate goal (user_constraint or g_ref)
        ConstraintMode mode = ConstraintMode::TARGET;
    };

    struct ComponentData {
        std::vector<uint64_t> nodes;
        std::unordered_set<uint64_t> node_set;
        std::vector<uint64_t> ports;
        std::unordered_set<uint64_t> port_set;
        std::vector<uint64_t> connections;

        std::map<uint64_t, std::vector<uint64_t>> port_outgoing;
        std::map<uint64_t, std::vector<uint64_t>> port_incoming;

        std::unordered_set<uint64_t> input_ports;          // P_K^in
        std::unordered_set<uint64_t> output_ports;         // P_K^out
        std::unordered_set<uint64_t> raw_nodes;            // Raw source nodes (0 active recipe in, 0 wired xin)
        std::unordered_set<uint64_t> raw_ports;            // B_K^raw
        std::unordered_set<uint64_t> imp_ports;            // B_K^imp
        std::unordered_set<uint64_t> export_ports;         // X_K
        std::unordered_set<uint64_t> sink_nodes;           // S_K
        std::unordered_set<uint64_t> sink_dedicated_nodes; // S_K^+

        std::unordered_map<uint64_t, ConstraintMode> resolved_modes;
        std::unordered_map<uint64_t, ConstraintMode> resolved_node_modes;
        std::vector<ActiveGoal> active_goals;              // G_K (port goals + node machine goals)
        std::unordered_set<uint64_t> target_serving_nodes; // T_K
        std::unordered_set<uint64_t> no_overflow_ports;    // Z_K
        std::vector<uint64_t> mixed_splitter_sink_conns;   // W_K^mix-sink
        std::vector<std::pair<uint64_t, std::vector<uint64_t>>> non_sink_splitters;
        std::vector<std::pair<uint64_t, std::vector<uint64_t>>> all_balances;
    };

    operations_research::MPSolver::OptimizationProblemType m_problemType;
    std::unique_ptr<operations_research::MPSolver> m_solver;

    double m_lastSolveTime = 0.0;
    std::string m_lastSolverStatus = "NOT_SOLVED";

    std::unordered_map<uint64_t, ConstraintMode> m_resolvedModes;
    std::unordered_map<uint64_t, ConstraintMode> m_resolvedNodeModes;
    std::unordered_map<uint64_t, double> m_goalSaturations;
    std::unordered_map<uint64_t, double> m_nodeGoalSaturations;
    std::unordered_map<uint64_t, std::vector<BottleneckCause>> m_portBottleneckCauses;
    std::unordered_map<uint64_t, std::vector<BottleneckCause>> m_nodeBottleneckCauses;
    std::unordered_set<uint64_t> m_bindingCapPorts;
    std::unordered_set<uint64_t> m_bindingCapNodes;
    std::unordered_map<uint64_t, gamedata::NodeMetricsResult> m_nodeMetrics;
    std::vector<gamedata::MetricTotal> m_totals;

    struct PortCapMeta {
        bool has_port_cap = false;
        double port_ub = 0.0;
        ConstraintMode port_mode = ConstraintMode::LIMIT;
        bool has_machine_cap = false;
        double machine_ub = 0.0;
        uint64_t machine_node_id = static_cast<uint64_t>(-1);
        ConstraintMode machine_mode = ConstraintMode::LIMIT;
    };

    std::unordered_map<uint64_t, operations_research::MPVariable*> m_portVariables;
    std::unordered_map<uint64_t, PortCapMeta> m_portCapMeta;
    std::unordered_map<uint64_t, operations_research::MPVariable*> m_connectionVariables;
    std::unordered_map<uint64_t, operations_research::MPVariable*> m_excessVariables;
    std::vector<std::tuple<operations_research::MPVariable*, operations_research::MPVariable*, double>> m_nonSinkBalanceVariables;
    std::vector<std::tuple<operations_research::MPVariable*, operations_research::MPVariable*, double>> m_balanceVariables;
    std::vector<operations_research::MPConstraint*> m_constraints;
    std::vector<double> m_solution;
    double m_rateScale = 1.0;
    bool m_relaxedFeasTol = false;
    bool m_useCachedFallbackSolution = false;
    std::unordered_map<uint64_t, double> m_cachedPortRates;
    std::unordered_map<uint64_t, double> m_cachedExcessRates;
    std::unordered_map<uint64_t, double> m_cachedConnRates;
    std::unordered_map<std::string, double> m_resourceScales;
    std::unordered_map<uint64_t, double> m_portScales;
    std::unordered_map<uint64_t, double> m_connScales;

    double portScale(uint64_t port_id) const;
    double connScale(uint64_t conn_id) const;
    void computeComponentResourceScales(const FactoryGraph& factory_graph, const ComponentData& comp);

    static bool isNodeActiveInSolver(const FactoryGraph& factory_graph, const Node& node);
    static bool findReferencePort(const FactoryGraph& factory_graph, const Node& node,
                                  uint64_t& out_port_id, double& out_amount_per_craft);
    static bool findNodeRefConstraintRate(const FactoryGraph& factory_graph, const Node& node,
                                          uint64_t& out_ref_port_id, double& out_g_ref);

    static std::vector<ComponentData> partitionComponents(const FactoryGraph& factory_graph);
    static void analyzeComponent(const FactoryGraph& factory_graph, ComponentData& comp);

    void clearComponentSolverState();
    void createComponentVariables(const FactoryGraph& factory_graph, const ComponentData& comp);
    void addComponentConstraints(const FactoryGraph& factory_graph, ComponentData& comp);
    void addRecipeConstraints(const FactoryGraph& factory_graph, const Node& node);
    void addConnectionConstraints(const FactoryGraph& factory_graph, ComponentData& comp);

    Terms buildMachineActivityTerms(const FactoryGraph& factory_graph,
                                    const std::vector<uint64_t>& candidate_nodes) const;

    struct LockedStageRow {
        operations_research::MPConstraint* constraint = nullptr;
        double scaled_obj = 0.0;
        bool maximize = false;
    };
    struct LockedZeroVar {
        operations_research::MPVariable* var = nullptr;
        double prev_ub = 0.0;
    };
    struct Stage1LockedGoalLb {
        operations_research::MPVariable* var = nullptr;
        double goal = 0.0;
        double prev_lb = 0.0;
    };

    operations_research::MPSolver::ResultStatus solveCurrentModel(
        bool allow_unbounded_retry = false,
        bool allow_feas_tol_relax = false);
    operations_research::MPSolver::ResultStatus solveComponentLexicographic(
        const FactoryGraph& factory_graph, const ComponentData& comp);
    operations_research::MPSolver::ResultStatus solveStage(
        const Terms& terms, bool maximize, double& objective_value,
        bool allow_feas_tol_relax = false);
    void lockStage(const Terms& terms, bool maximize, double objective_value, int stage_step = 1,
                   std::vector<LockedStageRow>* out_locked_rows = nullptr,
                   std::vector<LockedZeroVar>* out_locked_zeros = nullptr);
    void fixStage1OptimalFaceZeros(double obj_scale);
    void recordGoalBottleneckCauses(const FactoryGraph& factory_graph,
                                    const ComponentData& comp,
                                    const ActiveGoal& goal);
    void storeSolution();
    double solutionValue(const operations_research::MPVariable* var, double scale) const;

    void updateComponentGraph(FactoryGraph& factory_graph, const ComponentData& comp);
    static void zeroComponentGraph(FactoryGraph& factory_graph, const ComponentData& comp);
    void evaluatePostSolveMetrics(const FactoryGraph& factory_graph,
                                  const std::unordered_set<uint64_t>& failed_nodes);
    SolverResultStatus convertSolverStatus(operations_research::MPSolver::ResultStatus status) const;
};

#endif //FACTORYSOLVER_H

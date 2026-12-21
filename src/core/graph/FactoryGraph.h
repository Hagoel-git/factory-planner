#ifndef FACTORYGRAPH_H
#define FACTORYGRAPH_H
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include <absl/log/log.h>
#include <nlohmann/json.hpp>

#include "Connection.h"
#include "Node.h"
#include "Port.h"
#include "Subgraph.h"
#include "common/NumberFormat.h"
#include "core/data/GameData.h"
#include "core/data/GameDataLoader.h"
#include "core/data/NodeEvaluator.h"
#include "core/expr/UserMathExpr.h"

struct FormulaProblem {
    enum class TargetKind {
        PortConstraint,
        NodeMachineConstraint,
        NodeParam,
        ProjectGlobal
    };

    TargetKind kind = TargetKind::PortConstraint;
    uint64_t node_id = static_cast<uint64_t>(-1);
    uint64_t port_id = static_cast<uint64_t>(-1);
    std::string field_id;
    std::string formula;
    std::string error;
    std::string message;
};

class FactoryGraph {
public:
    uint64_t addNode(const std::string& name, std::string recipe_key, std::string machine_key = {});
    uint64_t addNodeWithParams(
        const std::string& name,
        std::string recipe_key,
        std::string machine_key,
        const std::unordered_map<std::string, gamedata::ParamValue>& initial_params);
    uint64_t addVirtualNode(NodeKind kind, const std::string& resource_key, std::string name = {});
    void restoreNode(const Node& node, const std::vector<Port>& ports);
    bool removeNode(uint64_t node_id);
    bool setNodeRecipe(uint64_t node_id, const std::string& recipe_key,
                       const std::unordered_map<std::string, uint64_t>& preassigned_port_ids = {},
                       std::string preferred_machine_key = {});
    ReplaceRecipeResult replaceNodeRecipe(uint64_t node_id, const std::string& recipe_key,
                                          const std::unordered_map<std::string, uint64_t>& preassigned_port_ids = {},
                                          std::string preferred_machine_key = {});
    bool changeMachine(uint64_t node_id, const std::string& machine_key,
                       const std::unordered_map<std::string, uint64_t>& preassigned_port_ids = {});

    bool setNodeParam(uint64_t node_id, const std::string& param_id, const gamedata::ParamValue& value);
    bool setNodeParamExpr(uint64_t node_id, const std::string& param_id, const std::optional<std::string>& expr);
    std::optional<gamedata::ParamValue> getNodeParam(uint64_t node_id, const std::string& param_id) const;
    std::optional<std::string> getNodeParamExpr(uint64_t node_id, const std::string& param_id) const;
    std::string getNodeParamExprError(uint64_t node_id, const std::string& param_id) const;

    bool setGlobalParam(const std::string& id, const gamedata::ParamValue& value);
    bool setGlobalParamExpr(const std::string& id, const std::optional<std::string>& expr);
    bool clearGlobalParam(const std::string& id);
    std::optional<gamedata::ParamValue> getGlobalParam(const std::string& id) const;
    std::optional<std::string> getGlobalParamExpr(const std::string& id) const;
    std::string getGlobalParamExprError(const std::string& id) const;
    const std::unordered_map<std::string, gamedata::ParamValue>& getGlobals() const { return m_globals; }
    const std::unordered_map<std::string, std::string>& getGlobalExprs() const { return m_globalExprs; }
    const std::unordered_map<std::string, std::string>& getGlobalExprErrors() const { return m_globalExprErrors; }
    const nlohmann::json& getUnresolvedGlobals() const { return m_unresolvedGlobals; }
    const gamedata::ResolvedGlobals& getResolvedGlobals() const { return m_resolvedGlobals; }
    uint64_t getGlobalsRevision() const { return m_globalsRevision; }
    uint64_t getEvalGen() const { return m_evalGen; }
    uint64_t getTopologyGen() const { return m_topologyGen; }
    uint64_t getGeometryGen() const { return m_topologyGen + m_geometryGen; }
    const gamedata::EntityVisibility& getEntityVisibility() const;
    bool isMachineVisibleForRecipe(std::string_view machineId, std::string_view recipeId) const;

    gamedata::RateUnit getRateUnit() const { return m_rateUnit; }
    void setRateUnit(gamedata::RateUnit unit) { m_rateUnit = unit; }
    numfmt::DisplayPrecision getDisplayPrecision() const { return m_displayPrecision; }
    void setDisplayPrecision(numfmt::DisplayPrecision precision) { m_displayPrecision = precision; }
    double toDisplayRate(double canonicalPerSec) const {
        return m_gameData->toDisplayRate(canonicalPerSec, m_rateUnit);
    }
    double fromDisplayRate(double displayVal) const {
        return m_gameData->fromDisplayRate(displayVal, m_rateUnit);
    }
    double toResourceDisplayRateInUnit(std::string_view resource_id, double canonicalPerSec, gamedata::RateUnit unit) const {
        const double base = m_gameData->isResourceRateInvariant(resource_id)
            ? canonicalPerSec
            : m_gameData->toDisplayRate(canonicalPerSec, unit);
        return base * m_gameData->resourceDisplayScale(resource_id);
    }
    double fromResourceDisplayRateInUnit(std::string_view resource_id, double displayVal, gamedata::RateUnit unit) const {
        const double scale = m_gameData->resourceDisplayScale(resource_id);
        const double unscaled = (scale > 0.0) ? (displayVal / scale) : displayVal;
        return m_gameData->isResourceRateInvariant(resource_id)
            ? unscaled
            : m_gameData->fromDisplayRate(unscaled, unit);
    }
    double toResourceDisplayRate(std::string_view resource_id, double canonicalPerSec) const {
        return toResourceDisplayRateInUnit(resource_id, canonicalPerSec, m_rateUnit);
    }
    double fromResourceDisplayRate(std::string_view resource_id, double displayVal) const {
        return fromResourceDisplayRateInUnit(resource_id, displayVal, m_rateUnit);
    }
    std::optional<numfmt::SiUnitSpec> resourceSiUnitSpec(std::string_view resource_id) const {
        if (!m_gameData->isResourceRateInvariant(resource_id)) {
            return std::nullopt;
        }
        return numfmt::parseSiUnit(m_gameData->resourceDisplayUnit(resource_id));
    }
    std::string formatResourceRateSuffix(std::string_view resource_id) const {
        const std::string kindUnit = m_gameData->resourceDisplayUnit(resource_id);
        if (m_gameData->isResourceRateInvariant(resource_id)) {
            return kindUnit;
        }
        const std::string rateSuffix = gamedata::rateUnitSuffix(m_rateUnit);
        return kindUnit.empty() ? rateSuffix : (kindUnit + rateSuffix);
    }
    std::string formatResourceRateSpacedSuffix(std::string_view resource_id) const {
        std::string suffix = formatResourceRateSuffix(resource_id);
        if (!suffix.empty() && suffix.front() != '/') {
            return " " + suffix;
        }
        return suffix;
    }

    void evaluateNode(uint64_t node_id);
    void evaluateDirtyNodes();
    void evaluateAllNodes();
    void markNodeDirty(uint64_t node_id);
    bool hasDirtyNodes() const;
    void updateWireStates();
    const gamedata::NodeEval* getNodeEval(uint64_t node_id) const;

    Node* getNode(uint64_t id);
    const Node* getNode(uint64_t id) const;
    bool setNodePosition(uint64_t node_id, const Vec2& pos);
    Vec2 getNodePosition(uint64_t node_id) const;
    [[nodiscard]] const std::vector<Node>& getNodes() const;

    bool isValidConnection(uint64_t from_port, uint64_t to_port);
    bool connectionExists(uint64_t from_port, uint64_t to_port) const;
    uint64_t addConnection(uint64_t from_port, uint64_t to_port);
    void restoreConnection(const Connection& connection);
    bool removeConnection(uint64_t conn_id);
    bool removeConnection(uint64_t from_port, uint64_t to_port);
    Connection* getConnection(uint64_t id);
    const Connection* getConnection(uint64_t id) const;
    Connection* getConnection(uint64_t from_port, uint64_t to_port);
    const Connection* getConnection(uint64_t from_port, uint64_t to_port) const;
    std::vector<Connection*> getConnectionsForPort(uint64_t id);
    std::vector<const Connection*> getConnectionsForPort(uint64_t id) const;
    [[nodiscard]] const std::vector<Connection>& getConnections() const;

    bool setConnectionWaypoints(uint64_t conn_id, std::vector<Vec2> waypoints);
    bool setConnectionLabelWaypoint(uint64_t conn_id, std::optional<size_t> label_waypoint_index);
    bool insertConnectionWaypoint(uint64_t conn_id, size_t index, const Vec2& pos, bool as_label_waypoint = false);
    bool moveConnectionWaypoint(uint64_t conn_id, size_t index, const Vec2& pos);
    bool removeConnectionWaypoint(uint64_t conn_id, size_t index);
    bool clearConnectionWaypoints(uint64_t conn_id);

    uint64_t addPort(const std::string& resource_key, uint64_t node_id,
                     const std::string& slot_key = "",
                     std::optional<uint64_t> preassigned_id = std::nullopt);
    bool removePort(uint64_t port_id);
    Port* getPort(uint64_t id);
    const Port* getPort(uint64_t id) const;
    Port* getPortBySlot(uint64_t node_id, const std::string& slot_key);
    const Port* getPortBySlot(uint64_t node_id, const std::string& slot_key) const;
    [[nodiscard]] const std::vector<Port>& getPorts() const;
    bool setPortConstraint(uint64_t port_id, double demand);
    bool setPortConstraint(uint64_t port_id, double demand, ConstraintMode mode);
    bool setPortConstraintExpr(uint64_t port_id, std::string expr, gamedata::RateUnit unit);
    bool setPortConstraintExpr(uint64_t port_id, std::string expr, gamedata::RateUnit unit, ConstraintMode mode);
    bool setPortConstraintMode(uint64_t port_id, ConstraintMode mode);
    std::string getPortConstraintEditExpr(uint64_t port_id) const;
    bool isInputPort(uint64_t port_id) const;

    bool setNodeMachineConstraint(uint64_t node_id, double machines);
    bool setNodeMachineConstraint(uint64_t node_id, double machines, ConstraintMode mode);
    bool setNodeMachineConstraintExpr(uint64_t node_id, std::string expr);
    bool setNodeMachineConstraintExpr(uint64_t node_id, std::string expr, ConstraintMode mode);
    bool setNodeMachineConstraintMode(uint64_t node_id, ConstraintMode mode);
    bool setNodeMuted(uint64_t node_id, bool muted);
    bool setNodeLocalOnly(uint64_t node_id, bool localOnly);

    // ---- Subgraph CRUD, properties, routing & hierarchy queries (Task S.1) ----
    uint64_t addSubgraph(std::string name,
                         uint64_t parent_id = kRootSubgraphId,
                         const Vec2& pos = {0.0f, 0.0f},
                         std::optional<uint64_t> preassigned_id = std::nullopt);
    void restoreSubgraph(const Subgraph& subgraph);
    bool removeSubgraph(uint64_t subgraph_id);
    Subgraph* getSubgraph(uint64_t id);
    const Subgraph* getSubgraph(uint64_t id) const;
    [[nodiscard]] const std::vector<Subgraph>& getSubgraphs() const;

    uint64_t getActiveSubgraphId() const { return m_activeSubgraphId; }
    bool setActiveSubgraphId(uint64_t subgraph_id);

    bool setNodeSubgraph(uint64_t node_id, uint64_t target_subgraph_id);
    bool setSubgraphParent(uint64_t subgraph_id, uint64_t new_parent_id);
    bool setSubgraphPosition(uint64_t subgraph_id, const Vec2& pos);
    bool setSubgraphName(uint64_t subgraph_id, std::string name);
    bool setSubgraphMuted(uint64_t subgraph_id, bool muted);
    bool setSubgraphAccentColor(uint64_t subgraph_id, std::string color);
    bool setSubgraphIcon(uint64_t subgraph_id, SubgraphIconSpec icon);
    bool setSubgraphHideUnwiredPins(uint64_t subgraph_id, bool hide);
    bool setSubgraphCamera(uint64_t subgraph_id, const SubgraphCamera& cam);
    bool setSubgraphPortalPosition(uint64_t subgraph_id, uint64_t peer_port_id, const Vec2& pos);
    bool eraseSubgraphPortalPosition(uint64_t subgraph_id, uint64_t peer_port_id);

    const CrossingWaypointData* getCrossingWaypoints(const CrossingWaypointKey& key) const;
    [[nodiscard]] const std::unordered_map<CrossingWaypointKey, CrossingWaypointData>& getAllCrossingWaypoints() const;
    void setCrossingWaypoints(const CrossingWaypointKey& key, CrossingWaypointData data);
    bool clearCrossingWaypoints(const CrossingWaypointKey& key);
    void pruneOrphanedRoutingData();

    bool isSubgraphEffectivelyMuted(uint64_t subgraph_id) const;
    bool isNodeEffectivelyMuted(uint64_t node_id) const;
    // Returns the nearest muted subgraph along [subgraph_id -> parent -> ... -> Root] (inclusive of subgraph_id).
    std::optional<uint64_t> getEffectiveMutingAncestor(uint64_t subgraph_id) const;
    bool isSubgraphDescendantOf(uint64_t candidate_id, uint64_t ancestor_id) const;
    bool isNodeInSubgraphSubtree(uint64_t node_id, uint64_t subgraph_id) const;
    std::vector<uint64_t> getSubgraphPath(uint64_t subgraph_id) const;
    std::string formatSubgraphPath(uint64_t subgraph_id, std::string_view sep = " / ") const;
    std::vector<uint64_t> collectSubgraphDescendantNodes(uint64_t subgraph_id) const;
    std::vector<uint64_t> collectSubgraphDescendantSubgraphs(uint64_t subgraph_id) const;
    std::vector<uint64_t> getDirectChildNodes(uint64_t subgraph_id) const;
    std::vector<uint64_t> getDirectChildSubgraphs(uint64_t subgraph_id) const;

    std::vector<FormulaProblem> collectFormulaProblems() const;

    void setMachinePreferred(const std::string& machineKey, bool preferred);
    bool isMachinePreferred(const std::string& machineKey) const;
    const std::vector<std::string>& getPreferredMachines() const { return m_preferredMachines; }
    std::string resolvePreferredMachine(const std::vector<std::string>& allowedMachines) const;

    void clear();

    nlohmann::json serialize() const;
    bool deserialize(const nlohmann::json& j, std::shared_ptr<const GameData> game_data);
    bool deserialize(const nlohmann::json& j, const GameData& game_data);

    const std::string& getLastLoadError() const { return m_lastLoadError; }
    const std::vector<std::string>& getLoadWarnings() const { return m_loadWarnings; }
    const std::vector<std::string>& getLastLoadWarnings() const { return m_loadWarnings; }

    const GameData& getGameData() const {
        return *m_gameData;
    }

    std::shared_ptr<const GameData> getGameDataShared() const {
        return m_gameData;
    }

    static std::shared_ptr<const GameData> defaultEmptyGameData() {
        static const std::shared_ptr<const GameData> kEmpty = []() {
            auto gd = std::make_shared<GameData>();
            gamedata::ensureBuiltInDefaultProfile(*gd);
            return std::shared_ptr<const GameData>(std::move(gd));
        }();
        return kEmpty;
    }

    static std::shared_ptr<const GameData> makeSharedGameData(GameData game_data) {
        gamedata::ensureBuiltInDefaultProfile(game_data);
        return std::make_shared<const GameData>(std::move(game_data));
    }

    static std::shared_ptr<const GameData> ensureSharedGameData(std::shared_ptr<const GameData> game_data) {
        if (!game_data) {
            return defaultEmptyGameData();
        }
        if (game_data->findProfile("default") != nullptr) {
            return game_data;
        }
        return makeSharedGameData(*game_data);
    }

    explicit FactoryGraph(std::shared_ptr<const GameData> game_data)
        : m_gameData(ensureSharedGameData(std::move(game_data))) {
        m_rateUnit = m_gameData->units.default_rate;
        refreshResolvedGlobals();
    }

    explicit FactoryGraph(GameData game_data)
        : FactoryGraph(makeSharedGameData(std::move(game_data))) {}

    ~FactoryGraph() = default;

private:
    std::shared_ptr<const GameData> m_gameData;
    gamedata::RateUnit m_rateUnit = gamedata::RateUnit::PerMin;
    numfmt::DisplayPrecision m_displayPrecision = numfmt::DisplayPrecision::Auto;
    std::unordered_map<std::string, gamedata::ParamValue> m_globals;
    std::unordered_map<std::string, std::string> m_globalExprs;
    std::unordered_map<std::string, std::string> m_globalExprErrors;
    nlohmann::json m_unresolvedGlobals = nlohmann::json::object();
    nlohmann::json m_invalidGlobalRaw = nlohmann::json::object();
    gamedata::ResolvedGlobals m_resolvedGlobals;
    struct NodeEvalEntry {
        gamedata::NodeEval eval;
        uint64_t globals_revision = 0;
        NodeKind kind = NodeKind::Recipe;
        bool is_unresolved = false;
        std::string recipe_key;
        std::string machine_key;
        std::string virtual_resource_key;
    };

    mutable gamedata::EntityVisibility m_entityVisibility;
    mutable bool m_visibilityDirty = true;
    mutable uint64_t m_visibilityRevision = 0;
    bool m_resolvedGlobalsDirty = true;
    bool m_allNodesDirty = false;
    uint64_t m_globalsRevision = 1;
    uint64_t m_evalGen = 1;
    uint64_t m_topologyGen = 1;
    uint64_t m_geometryGen = 1;
    std::unordered_set<uint64_t> m_dirtyNodes;
    std::unordered_map<uint64_t, NodeEvalEntry> m_nodeEvals;

    std::string m_lastLoadError;
    std::vector<std::string> m_loadWarnings;
    bool m_warnedUnresolvedParam = false;

    std::vector<Node> m_nodes;
    std::vector<Port> m_ports;
    std::vector<Connection> m_connections;
    std::vector<Subgraph> m_subgraphs;

    // Hash maps for O(1) lookups
    std::unordered_map<uint64_t, size_t> m_nodeIdToIndex;
    std::unordered_map<uint64_t, size_t> m_portIdToIndex;
    std::unordered_map<uint64_t, size_t> m_connectionIdToIndex;
    std::unordered_map<uint64_t, size_t> m_subgraphIdToIndex;

    std::unordered_multimap<uint64_t, uint64_t> m_connectionsByPort;
    std::unordered_map<CrossingWaypointKey, CrossingWaypointData> m_crossingWaypoints;
    std::vector<std::string> m_preferredMachines;

    uint64_t m_nextNodeId = 0;
    uint64_t m_nextPortId = 0;
    uint64_t m_nextConnectionId = 0;
    uint64_t m_nextSubgraphId = 1; // 0 is reserved for kRootSubgraphId
    uint64_t m_activeSubgraphId = kRootSubgraphId;

    void addNodeToIndex(uint64_t id, size_t index) { m_nodeIdToIndex[id] = index; }
    void addPortToIndex(uint64_t id, size_t index) { m_portIdToIndex[id] = index; }
    void addConnectionToIndex(uint64_t id, size_t index) { m_connectionIdToIndex[id] = index; }
    void addSubgraphToIndex(uint64_t id, size_t index) { m_subgraphIdToIndex[id] = index; }
    void removeNodeFromIndex(uint64_t id) { m_nodeIdToIndex.erase(id); }
    void removePortFromIndex(uint64_t id) { m_portIdToIndex.erase(id); }
    void removeConnectionFromIndex(uint64_t id) { m_connectionIdToIndex.erase(id); }
    void removeSubgraphFromIndex(uint64_t id) { m_subgraphIdToIndex.erase(id); }

    void refreshResolvedGlobals();
    void evaluateNodeImpl(Node& node, bool updateIncidentWires);
    bool setNodeRecipeImpl(uint64_t node_id, const std::string& recipe_key,
                           const std::unordered_map<std::string, uint64_t>& preassigned_port_ids,
                           std::string preferred_machine_key,
                           bool evaluate_now);
    bool applyNodeParamNoEval(Node& node, const std::string& param_id, const gamedata::ParamValue& value);
    void updateWireState(Connection& conn);
    void updateWireStatesForNode(uint64_t node_id);
    void recomputePortConstraintCache(Port& port) const;
    void recomputeNodeMachineConstraintCache(Node& node) const;
    void migrateNodeParams(Node& node, const std::string& oldMachineKey,
                           const std::string& oldRecipeKey,
                           const std::string& newMachineKey,
                           const std::string& newRecipeKey) const;

    nlohmann::json serializePortConstraints(const Node& node) const;
    nlohmann::json serializePortConstraintModes(const Node& node) const;

    void deserializeSubgraphs(const nlohmann::json& j);
    void deserializeCrossingWaypoints(const nlohmann::json& j);
    void deserializeNode(const nlohmann::json& node_json, const GameData& game_data);
    void applyStoredPortConstraints(Port& p, const std::string& originalIdStr,
                                    const nlohmann::json& constraints,
                                    const nlohmann::json& constraintModes);
    void deserializeConnection(const nlohmann::json& conn_json);
};

#endif //FACTORYGRAPH_H

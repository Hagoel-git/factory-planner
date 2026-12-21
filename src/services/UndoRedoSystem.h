#ifndef UNDOREDOSYSTEM_H
#define UNDOREDOSYSTEM_H
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/CopyBuffer.h"
#include "common/NumberFormat.h"
#include "core/data/GameDataV4.h"
#include "core/graph/GraphMath.h"
#include "core/graph/Node.h"
#include "core/graph/NodeLayout.h"
#include "core/graph/Subgraph.h"

class FactoryGraph;

struct CommandFlags {
    bool needsSolve;
    bool needsRebuild;
};

class Command {
public:
    virtual ~Command() = default;
    virtual void execute(FactoryGraph& graph) = 0;
    virtual void undo(FactoryGraph& graph) = 0;
    virtual CommandFlags getFlags() const { return CommandFlags{false, false}; }
    virtual std::string getDescription() const = 0;
};

class CompositeCommand : public Command {
private:
    std::vector<std::unique_ptr<Command>> commands;
    std::string description;
    CommandFlags flags;
public:
    explicit CompositeCommand(std::string desc, CommandFlags flags = {true, true})
        : description(std::move(desc)), flags(flags) {}
    void addCommand(std::unique_ptr<Command> command) {
        commands.push_back(std::move(command));
    }
    void execute(FactoryGraph& graph) override {
        for (const auto& cmd : commands) {
            cmd->execute(graph);
        }
    }
    void undo(FactoryGraph& graph) override {
        for (auto it = commands.rbegin(); it != commands.rend(); ++it) {
            (*it)->undo(graph);
        }
    }
    CommandFlags getFlags() const override { return flags; }
    std::string getDescription() const override {
        return description;
    }
    bool isEmpty() const {
        return commands.empty();
    }
};

class AddNodeCommand : public Command {
private:
    std::string nodeName;
    std::string recipeKey;
    std::string machineKey;
    uint64_t fromPort;
    std::vector<uint64_t> extraConnectPorts;
    Vec2 position;
    uint64_t subgraphId;

    Node nodeData;
    std::vector<Port> ports_data;
    Connection connectionData;
    std::vector<Connection> extraConnectionsData;
    bool executed;
public:
    AddNodeCommand(std::string name, std::string recipeKey, uint64_t fromPort, const Vec2& pos,
                   std::string machineKey = {}, uint64_t subgraphId = kRootSubgraphId,
                   std::vector<uint64_t> extraConnectPorts = {})
        : nodeName(std::move(name)),
          recipeKey(std::move(recipeKey)),
          machineKey(std::move(machineKey)),
          fromPort(fromPort),
          extraConnectPorts(std::move(extraConnectPorts)),
          position(pos),
          subgraphId(subgraphId),
          nodeData(),
          connectionData(-1, -1, -1, ""),
          executed(false) {
    }
    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, true}; }
    std::string getDescription() const override { return "Add Node: " + nodeName; }
    uint64_t getCreatedNodeId() const { return executed ? nodeData.id : static_cast<uint64_t>(-1); }
};

class AddVirtualNodeCommand : public Command {
private:
    NodeKind kind;
    std::string resourceKey;
    std::string nodeName;
    uint64_t fromPort;
    std::vector<uint64_t> extraConnectPorts;
    Vec2 position;
    uint64_t subgraphId;

    Node nodeData;
    std::vector<Port> ports_data;
    Connection connectionData;
    std::vector<Connection> extraConnectionsData;
    bool executed;
public:
    AddVirtualNodeCommand(NodeKind kind, std::string resourceKey, uint64_t fromPort, const Vec2& pos,
                          std::string name = {}, uint64_t subgraphId = kRootSubgraphId,
                          std::vector<uint64_t> extraConnectPorts = {})
        : kind(kind),
          resourceKey(std::move(resourceKey)),
          nodeName(std::move(name)),
          fromPort(fromPort),
          extraConnectPorts(std::move(extraConnectPorts)),
          position(pos),
          subgraphId(subgraphId),
          nodeData(),
          connectionData(-1, -1, -1, ""),
          executed(false) {
    }
    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, true}; }
    std::string getDescription() const override {
        return std::string(kind == NodeKind::ResourceSource ? "Add Import: " : "Add Export: ") +
               (!nodeName.empty() ? nodeName : resourceKey);
    }
    uint64_t getCreatedNodeId() const { return executed ? nodeData.id : static_cast<uint64_t>(-1); }
    uint64_t getCreatedPortId() const {
        if (!executed || ports_data.empty()) return static_cast<uint64_t>(-1);
        return ports_data.front().id;
    }
    uint64_t getCreatedConnectionId() const {
        return (executed && connectionData.from_port != static_cast<uint64_t>(-1))
            ? connectionData.id
            : static_cast<uint64_t>(-1);
    }
};

class RemoveNodeCommand : public Command {
private:
    uint64_t id;
    std::string nodeName;

    Node nodeData;
    std::vector<Port> ports_data;
    std::vector<Connection> connections_data;
    bool executed;
public:
    explicit RemoveNodeCommand(uint64_t id)
        : id(id), nodeName(), nodeData(), executed(false) {
    }
    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, true}; }
    std::string getDescription() const override {
        return "Remove Node: " + (!nodeName.empty() ? nodeName : nodeData.name);
    }
};

class AddConnectionCommand : public Command {
private:
    uint64_t fromPort;
    uint64_t toPort;

    Connection connectionData;
    bool executed;
public:
    AddConnectionCommand(uint64_t fromPort, uint64_t toPort)
        : fromPort(fromPort), toPort(toPort), connectionData(-1, -1, -1, ""), executed(false) {
    }
    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, false}; }
    std::string getDescription() const override {
        return "Add Connection: " + std::to_string(fromPort) + " -> " + std::to_string(toPort);
    }
};

class RemoveConnectionCommand : public Command {
private:
    uint64_t fromPort;
    uint64_t toPort;

    Connection connectionData;
public:
    RemoveConnectionCommand(uint64_t fromPort, uint64_t toPort)
        : fromPort(fromPort), toPort(toPort), connectionData(-1, -1, -1, "") {
    }
    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, false}; }
    std::string getDescription() const override {
        return "Remove Connection: " + std::to_string(fromPort) + " -> " + std::to_string(toPort);
    }
};

// Headless recursive CopyBuffer builder for nodes and subgraphs (Subgraphs spec §6.4).
CopyBuffer buildCopyBufferFromSelection(
    const FactoryGraph& graph,
    std::span<const uint64_t> selectedNodeIds,
    std::span<const uint64_t> selectedSubgraphIds = {});

class PasteCommand : public Command {
private:
    CopyBuffer copy_buffer;
    bool mapExternalConnections;
    std::optional<Vec2> pasteAnchor;
    uint64_t targetSubgraphId;

    std::vector<Subgraph> pastedSubgraphs; // Top-down restoration order
    std::vector<Node> pastedNodes;
    std::unordered_multimap<uint64_t, Port> pastedPorts;
    std::vector<Connection> pastedConnections;
    std::vector<std::pair<CrossingWaypointKey, CrossingWaypointData>> pastedCrossingWaypoints;
    std::vector<uint64_t> pastedTopLevelNodeIds;
    std::vector<uint64_t> pastedTopLevelSubgraphIds;
    bool executed;
public:
    PasteCommand(CopyBuffer copy_buffer, bool map_external_connections,
                 std::optional<Vec2> paste_anchor = std::nullopt,
                 uint64_t target_subgraph_id = kRootSubgraphId)
        : copy_buffer(std::move(copy_buffer)),
          mapExternalConnections(map_external_connections),
          pasteAnchor(paste_anchor),
          targetSubgraphId(target_subgraph_id),
          executed(false) {
    }

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, true}; }
    std::string getDescription() const override {
        if (!copy_buffer.subgraphs.empty()) {
            return "Pasted " + std::to_string(copy_buffer.nodes.size()) + " nodes, " +
                   std::to_string(copy_buffer.subgraphs.size()) + " subgraphs";
        }
        return "Pasted " + std::to_string(copy_buffer.nodes.size()) + " nodes";
    }
    const std::vector<Node>& getPastedNodes() const { return pastedNodes; }
    const std::vector<Subgraph>& getPastedSubgraphs() const { return pastedSubgraphs; }
    const std::vector<uint64_t>& getPastedTopLevelNodeIds() const { return pastedTopLevelNodeIds; }
    const std::vector<uint64_t>& getPastedTopLevelSubgraphIds() const { return pastedTopLevelSubgraphIds; }
};

class ChangeNodeParamCommand : public Command {
private:
    struct FormulaTag {};

    uint64_t nodeId;
    std::string paramId;
    bool isFormulaEdit = false;
    std::optional<gamedata::ParamValue> oldValue;
    gamedata::ParamValue newValue;
    std::optional<std::string> oldFormula;
    std::optional<std::string> newFormula;

    ChangeNodeParamCommand(FormulaTag, uint64_t nodeId, std::string paramId,
                           std::optional<std::string> oldFormula,
                           std::optional<std::string> newFormula)
        : nodeId(nodeId),
          paramId(std::move(paramId)),
          isFormulaEdit(true),
          oldFormula(std::move(oldFormula)),
          newFormula(std::move(newFormula)) {
    }
public:
    ChangeNodeParamCommand(uint64_t nodeId, std::string paramId,
                           std::optional<gamedata::ParamValue> oldValue,
                           gamedata::ParamValue newValue)
        : nodeId(nodeId),
          paramId(std::move(paramId)),
          oldValue(std::move(oldValue)),
          newValue(std::move(newValue)) {
    }

    ChangeNodeParamCommand(uint64_t nodeId, std::string paramId,
                           gamedata::ParamValue oldValue,
                           gamedata::ParamValue newValue)
        : nodeId(nodeId),
          paramId(std::move(paramId)),
          oldValue(std::move(oldValue)),
          newValue(std::move(newValue)) {
    }

    static std::unique_ptr<ChangeNodeParamCommand> forFormula(
        uint64_t nodeId, std::string paramId,
        std::optional<std::string> oldFormula,
        std::optional<std::string> newFormula) {
        return std::unique_ptr<ChangeNodeParamCommand>(
            new ChangeNodeParamCommand(FormulaTag{}, nodeId, std::move(paramId),
                                       std::move(oldFormula), std::move(newFormula)));
    }

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, false}; }
    std::string getDescription() const override {
        return "Change Node Parameter '" + paramId + "' on Node ID " + std::to_string(nodeId);
    }
};

class SetPortConstraintCommand : public Command {
private:
    uint64_t portId;
    bool isFormulaEdit = false;
    double oldConstraint = -1.0;
    double newConstraint = -1.0;
    std::string oldExpr;
    gamedata::RateUnit oldUnit = gamedata::RateUnit::PerSecond;
    std::string newExpr;
    gamedata::RateUnit newUnit = gamedata::RateUnit::PerSecond;
    bool hasModeChange = false;
    ConstraintMode oldMode = ConstraintMode::AUTO;
    ConstraintMode newMode = ConstraintMode::AUTO;
public:
    SetPortConstraintCommand(uint64_t portId, double oldConstraint, double newConstraint)
        : portId(portId), oldConstraint(oldConstraint), newConstraint(newConstraint) {
    }
    SetPortConstraintCommand(uint64_t portId, double oldConstraint, double newConstraint,
                             ConstraintMode oldMode, ConstraintMode newMode)
        : portId(portId),
          oldConstraint(oldConstraint),
          newConstraint(newConstraint),
          hasModeChange(true),
          oldMode(oldMode),
          newMode(newMode) {
    }
    SetPortConstraintCommand(uint64_t portId,
                             std::string oldExpr, gamedata::RateUnit oldUnit,
                             std::string newExpr, gamedata::RateUnit newUnit)
        : portId(portId),
          isFormulaEdit(true),
          oldExpr(std::move(oldExpr)),
          oldUnit(oldUnit),
          newExpr(std::move(newExpr)),
          newUnit(newUnit) {
    }
    SetPortConstraintCommand(uint64_t portId,
                             std::string oldExpr, gamedata::RateUnit oldUnit,
                             std::string newExpr, gamedata::RateUnit newUnit,
                             ConstraintMode oldMode, ConstraintMode newMode)
        : portId(portId),
          isFormulaEdit(true),
          oldExpr(std::move(oldExpr)),
          oldUnit(oldUnit),
          newExpr(std::move(newExpr)),
          newUnit(newUnit),
          hasModeChange(true),
          oldMode(oldMode),
          newMode(newMode) {
    }
    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, false}; }
    std::string getDescription() const override {
        if (isFormulaEdit) {
            return "Set Port Constraint: Port ID " + std::to_string(portId) +
                   " from '" + oldExpr + "' to '" + newExpr + "'";
        }
        return "Set Port Constraint: Port ID " + std::to_string(portId) +
               " from " + std::to_string(oldConstraint) + " to " + std::to_string(newConstraint);
    }
};

class SetPortConstraintModeCommand : public Command {
private:
    uint64_t portId;
    ConstraintMode oldMode;
    ConstraintMode newMode;
public:
    SetPortConstraintModeCommand(uint64_t portId, ConstraintMode oldMode, ConstraintMode newMode)
        : portId(portId), oldMode(oldMode), newMode(newMode) {
    }
    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, false}; }
    std::string getDescription() const override {
        return "Set Port Constraint Mode: Port ID " + std::to_string(portId) + " from " +
               constraintModeToString(oldMode) + " to " + constraintModeToString(newMode);
    }
};

class SetNodeMachineConstraintCommand : public Command {
private:
    uint64_t nodeId;
    std::string oldExpr;
    std::string newExpr;
    bool hasModeChange = false;
    ConstraintMode oldMode = ConstraintMode::AUTO;
    ConstraintMode newMode = ConstraintMode::AUTO;
public:
    SetNodeMachineConstraintCommand(uint64_t nodeId, std::string oldExpr, std::string newExpr)
        : nodeId(nodeId), oldExpr(std::move(oldExpr)), newExpr(std::move(newExpr)) {
    }
    SetNodeMachineConstraintCommand(uint64_t nodeId, std::string oldExpr, std::string newExpr,
                                    ConstraintMode oldMode, ConstraintMode newMode)
        : nodeId(nodeId),
          oldExpr(std::move(oldExpr)),
          newExpr(std::move(newExpr)),
          hasModeChange(true),
          oldMode(oldMode),
          newMode(newMode) {
    }
    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, false}; }
    std::string getDescription() const override {
        return "Set Machine Constraint: Node ID " + std::to_string(nodeId) +
               " from '" + oldExpr + "' to '" + newExpr + "'";
    }
};

class ToggleNodeMutedCommand : public Command {
private:
    uint64_t nodeId;
    bool oldMuted;
    bool newMuted;
public:
    ToggleNodeMutedCommand(uint64_t nodeId, bool oldMuted, bool newMuted)
        : nodeId(nodeId), oldMuted(oldMuted), newMuted(newMuted) {
    }
    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, false}; }
    std::string getDescription() const override {
        return std::string(newMuted ? "Mute" : "Unmute") + " Node ID " + std::to_string(nodeId);
    }
};

class MoveNodeCommand : public Command {
private:
    Vec2 oldPosition;
    Vec2 newPosition;
    uint64_t nodeId;
public:
    MoveNodeCommand(uint64_t nodeId, const Vec2& oldPosition, const Vec2& newPosition)
        : oldPosition(oldPosition), newPosition(newPosition), nodeId(nodeId) {
    }
    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{false, true}; }
    std::string getDescription() const override {
        return "Change Node Position: Node ID " + std::to_string(nodeId) +
               " from (" + std::to_string(oldPosition.x) + ", " + std::to_string(oldPosition.y) +
               ") to (" + std::to_string(newPosition.x) + ", " + std::to_string(newPosition.y) + ")";
    }
};

class AddWaypointCommand : public Command {
private:
    uint64_t connId;
    size_t insertIndex;
    Vec2 position;
    bool asLabelWaypoint = false;
    std::optional<size_t> oldLabelWaypointIndex;
    bool capturedOldLabel = false;
public:
    AddWaypointCommand(uint64_t connId, size_t insertIndex, const Vec2& position, bool asLabelWaypoint = false)
        : connId(connId), insertIndex(insertIndex), position(position), asLabelWaypoint(asLabelWaypoint) {
    }
    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{false, false}; }
    std::string getDescription() const override {
        return "Add Waypoint on Link ID " + std::to_string(connId);
    }
};

class MoveWaypointCommand : public Command {
private:
    uint64_t connId;
    size_t index;
    Vec2 oldPosition;
    Vec2 newPosition;
public:
    MoveWaypointCommand(uint64_t connId, size_t index, const Vec2& oldPosition, const Vec2& newPosition)
        : connId(connId), index(index), oldPosition(oldPosition), newPosition(newPosition) {
    }
    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{false, false}; }
    std::string getDescription() const override {
        return "Move Waypoint #" + std::to_string(index) + " on Link ID " + std::to_string(connId);
    }
};

class RemoveWaypointCommand : public Command {
private:
    uint64_t connId;
    size_t index;
    Vec2 oldPosition;
    std::optional<size_t> oldLabelWaypointIndex;
    bool capturedOldLabel = false;
public:
    RemoveWaypointCommand(uint64_t connId, size_t index, const Vec2& oldPosition)
        : connId(connId), index(index), oldPosition(oldPosition) {
    }
    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{false, false}; }
    std::string getDescription() const override {
        return "Remove Waypoint #" + std::to_string(index) + " on Link ID " + std::to_string(connId);
    }
};

class ClearWaypointsCommand : public Command {
private:
    uint64_t connId;
    std::vector<Vec2> oldWaypoints;
    std::optional<size_t> oldLabelWaypointIndex;
    bool capturedOldLabel = false;
public:
    ClearWaypointsCommand(uint64_t connId, std::vector<Vec2> oldWaypoints)
        : connId(connId), oldWaypoints(std::move(oldWaypoints)) {
    }
    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{false, false}; }
    std::string getDescription() const override {
        return "Clear Waypoints on Link ID " + std::to_string(connId);
    }
};

class SetConnectionWaypointsCommand : public Command {
private:
    uint64_t connId;
    std::vector<Vec2> oldWaypoints;
    std::optional<size_t> oldLabelWaypointIndex;
    std::vector<Vec2> newWaypoints;
    std::optional<size_t> newLabelWaypointIndex;
public:
    SetConnectionWaypointsCommand(uint64_t connId,
                                  std::vector<Vec2> oldWaypoints,
                                  std::optional<size_t> oldLabelWaypointIndex,
                                  std::vector<Vec2> newWaypoints,
                                  std::optional<size_t> newLabelWaypointIndex = std::nullopt)
        : connId(connId),
          oldWaypoints(std::move(oldWaypoints)),
          oldLabelWaypointIndex(oldLabelWaypointIndex),
          newWaypoints(std::move(newWaypoints)),
          newLabelWaypointIndex(newLabelWaypointIndex) {
    }
    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{false, false}; }
    std::string getDescription() const override {
        return "Update Waypoints on Link ID " + std::to_string(connId);
    }
};

struct NodeMoveSpec {
    uint64_t nodeId = 0;
    Vec2 oldPosition{};
    Vec2 newPosition{};
};

struct SubgraphMoveSpec {
    uint64_t subgraphId = 0;
    Vec2 oldPosition{};
    Vec2 newPosition{};
};

struct PortalMoveSpec {
    uint64_t peerPortId = 0;
    std::optional<Vec2> oldSavedPosition; // std::nullopt if portal was auto-placed prior to drag
    Vec2 oldEffectivePosition{};          // Effective position prior to drag (for waypoint delta)
    Vec2 newPosition{};
};

// Builds a MoveNodeCommand or CompositeCommand moving the specified nodes and
// co-translating waypoints on every connection whose both endpoint nodes are moved.
std::unique_ptr<Command> buildMoveNodesWithWaypointsCommand(
    const FactoryGraph& graph,
    const std::vector<NodeMoveSpec>& moves,
    const std::unordered_map<uint64_t, std::vector<Vec2>>* initialWaypointsOverride = nullptr);

// Extended multi-item move builder for Subgraphs (§6.3): moves direct nodes, child Subgraph Cards,
// and Boundary Portals together while co-translating both same-subgraph Connection::waypoints and
// per-canvas CrossingWaypointData whose both visual endpoints move together.
std::unique_ptr<Command> buildMoveCanvasItemsWithWaypointsCommand(
    const FactoryGraph& graph,
    uint64_t activeSubgraphId,
    const std::vector<NodeMoveSpec>& nodeMoves,
    const std::vector<SubgraphMoveSpec>& subgraphMoves,
    const std::vector<PortalMoveSpec>& portalMoves = {},
    const std::unordered_map<uint64_t, std::vector<Vec2>>* initialWaypointsOverride = nullptr,
    const std::unordered_map<CrossingWaypointKey, CrossingWaypointData>* initialCrossingWaypointsOverride = nullptr);

// ============================================================================
// Subgraph Commands (Subgraphs Spec §6.2, §6.3)
// ============================================================================

class CreateSubgraphCommand : public Command {
private:
    std::string m_name;
    uint64_t m_parentId = kRootSubgraphId;
    Vec2 m_position{0.0f, 0.0f};
    Subgraph m_createdSubgraph;
    bool m_executed = false;
public:
    CreateSubgraphCommand(std::string name,
                          uint64_t parentId = kRootSubgraphId,
                          const Vec2& pos = {0.0f, 0.0f})
        : m_name(std::move(name)), m_parentId(parentId), m_position(pos) {}

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{false, true}; }
    std::string getDescription() const override {
        return "Create Subgraph: " + (!m_createdSubgraph.name.empty() ? m_createdSubgraph.name : m_name);
    }
    uint64_t getCreatedSubgraphId() const { return m_executed ? m_createdSubgraph.id : kRootSubgraphId; }
};

class GroupSubgraphCommand : public Command {
private:
    struct MovedItem {
        uint64_t id = 0;
        Vec2 oldPos{};
        Vec2 newPos{};
    };
    struct ConnWaypointChange {
        uint64_t connId = 0;
        std::vector<Vec2> oldWaypoints;
        std::optional<size_t> oldLabelIdx;
        std::vector<Vec2> newWaypoints;
        std::optional<size_t> newLabelIdx;
    };

    uint64_t m_parentId = kRootSubgraphId;
    std::vector<uint64_t> m_inputNodeIds;
    std::vector<uint64_t> m_inputSubgraphIds;
    std::string m_requestedName;
    std::optional<Vec2> m_cardPositionOverride;

    Subgraph m_createdSubgraph;
    std::vector<MovedItem> m_movedNodes;
    std::vector<MovedItem> m_movedSubgraphs;
    std::vector<ConnWaypointChange> m_connWaypointChanges;
    std::vector<std::pair<CrossingWaypointKey, CrossingWaypointData>> m_removedCrossingWaypoints;
    std::vector<std::pair<CrossingWaypointKey, CrossingWaypointData>> m_migratedCrossingWaypoints;
    bool m_executed = false;
public:
    GroupSubgraphCommand(uint64_t parentId,
                         std::vector<uint64_t> nodeIds,
                         std::vector<uint64_t> childSubgraphIds = {},
                         std::string name = {},
                         std::optional<Vec2> cardPositionOverride = std::nullopt)
        : m_parentId(parentId),
          m_inputNodeIds(std::move(nodeIds)),
          m_inputSubgraphIds(std::move(childSubgraphIds)),
          m_requestedName(std::move(name)),
          m_cardPositionOverride(cardPositionOverride) {}

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{false, true}; }
    std::string getDescription() const override {
        return "Group Subgraph: " + (!m_createdSubgraph.name.empty() ? m_createdSubgraph.name : m_requestedName);
    }
    uint64_t getCreatedSubgraphId() const { return m_executed ? m_createdSubgraph.id : kRootSubgraphId; }
};

class UngroupSubgraphCommand : public Command {
private:
    struct ChildState {
        uint64_t id = 0;
        Vec2 oldPos{};
        Vec2 newPos{};
        bool oldMuted = false;
        bool newMuted = false;
    };
    struct ConnWaypointChange {
        uint64_t connId = 0;
        std::vector<Vec2> oldWaypoints;
        std::optional<size_t> oldLabelIdx;
        std::vector<Vec2> newWaypoints;
        std::optional<size_t> newLabelIdx;
    };

    uint64_t m_subgraphId = kRootSubgraphId;
    Subgraph m_removedSubgraph;
    std::vector<ChildState> m_childNodes;
    std::vector<ChildState> m_childSubgraphs;
    std::vector<uint64_t> m_ungroupedNodeIds;
    std::vector<uint64_t> m_ungroupedSubgraphIds;
    std::vector<ConnWaypointChange> m_connWaypointChanges;
    std::vector<std::pair<CrossingWaypointKey, CrossingWaypointData>> m_removedCrossingWaypoints;
    std::vector<std::pair<CrossingWaypointKey, CrossingWaypointData>> m_migratedCrossingWaypoints;
    bool m_executed = false;
public:
    explicit UngroupSubgraphCommand(uint64_t subgraphId)
        : m_subgraphId(subgraphId) {}

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{false, true}; }
    std::string getDescription() const override {
        return "Ungroup Subgraph: " + (!m_removedSubgraph.name.empty() ? m_removedSubgraph.name : std::to_string(m_subgraphId));
    }
    const std::vector<uint64_t>& getUngroupedNodeIds() const { return m_ungroupedNodeIds; }
    const std::vector<uint64_t>& getUngroupedSubgraphIds() const { return m_ungroupedSubgraphIds; }
};

class SetSubgraphMembershipCommand : public Command {
private:
    struct ItemMove {
        uint64_t id = 0;
        uint64_t oldParentId = kRootSubgraphId;
        Vec2 oldPos{};
        Vec2 newPos{};
    };
    struct ConnWaypointChange {
        uint64_t connId = 0;
        std::vector<Vec2> oldWaypoints;
        std::optional<size_t> oldLabelIdx;
        std::vector<Vec2> newWaypoints;
        std::optional<size_t> newLabelIdx;
    };

    uint64_t m_targetSubgraphId = kRootSubgraphId;
    std::vector<uint64_t> m_inputNodeIds;
    std::vector<uint64_t> m_inputSubgraphIds;
    std::optional<Vec2> m_positionDeltaOverride;

    std::vector<ItemMove> m_movedNodes;
    std::vector<ItemMove> m_movedSubgraphs;
    std::vector<ConnWaypointChange> m_connWaypointChanges;
    std::vector<std::pair<CrossingWaypointKey, CrossingWaypointData>> m_removedCrossingWaypoints;
    std::vector<std::pair<CrossingWaypointKey, CrossingWaypointData>> m_migratedCrossingWaypoints;
    bool m_executed = false;
public:
    SetSubgraphMembershipCommand(uint64_t targetSubgraphId,
                                 std::vector<uint64_t> nodeIds,
                                 std::vector<uint64_t> subgraphIds = {},
                                 std::optional<Vec2> positionDeltaOverride = std::nullopt)
        : m_targetSubgraphId(targetSubgraphId),
          m_inputNodeIds(std::move(nodeIds)),
          m_inputSubgraphIds(std::move(subgraphIds)),
          m_positionDeltaOverride(positionDeltaOverride) {}

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, true}; }
    std::string getDescription() const override {
        return "Move to Subgraph " + std::to_string(m_targetSubgraphId);
    }
    bool didMoveAnything() const { return m_executed && (!m_movedNodes.empty() || !m_movedSubgraphs.empty()); }
};

class DeleteSubgraphCommand : public Command {
private:
    struct ExternalPortalEntry {
        uint64_t subgraphId = kRootSubgraphId;
        uint64_t peerPortId = 0;
        Vec2 position{};
    };

    uint64_t m_subgraphId = kRootSubgraphId;
    std::string m_subgraphName;
    std::vector<Subgraph> m_deletedSubgraphs; // Top-down order
    std::vector<Node> m_deletedNodes;
    std::unordered_multimap<uint64_t, Port> m_deletedPortsByNode;
    std::vector<Connection> m_deletedConnections;
    std::vector<std::pair<CrossingWaypointKey, CrossingWaypointData>> m_deletedCrossingWaypoints;
    std::vector<ExternalPortalEntry> m_deletedExternalPortals;
    bool m_executed = false;
public:
    explicit DeleteSubgraphCommand(uint64_t subgraphId)
        : m_subgraphId(subgraphId) {}

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, true}; }
    std::string getDescription() const override {
        return "Delete Subgraph: " + (!m_subgraphName.empty() ? m_subgraphName : std::to_string(m_subgraphId));
    }
};

class MoveSubgraphCommand : public Command {
private:
    uint64_t m_subgraphId = kRootSubgraphId;
    Vec2 m_oldPosition{};
    Vec2 m_newPosition{};
public:
    MoveSubgraphCommand(uint64_t subgraphId, const Vec2& oldPosition, const Vec2& newPosition)
        : m_subgraphId(subgraphId), m_oldPosition(oldPosition), m_newPosition(newPosition) {}

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{false, true}; }
    std::string getDescription() const override {
        return "Move Subgraph ID " + std::to_string(m_subgraphId);
    }
};

class MovePortalCommand : public Command {
private:
    uint64_t m_subgraphId = kRootSubgraphId;
    uint64_t m_peerPortId = 0;
    std::optional<Vec2> m_oldSavedPosition;
    std::optional<Vec2> m_newPosition;
public:
    MovePortalCommand(uint64_t subgraphId,
                      uint64_t peerPortId,
                      std::optional<Vec2> oldSavedPosition,
                      const Vec2& newPosition)
        : m_subgraphId(subgraphId),
          m_peerPortId(peerPortId),
          m_oldSavedPosition(oldSavedPosition),
          m_newPosition(newPosition) {}

    MovePortalCommand(uint64_t subgraphId,
                      uint64_t peerPortId,
                      std::optional<Vec2> oldSavedPosition,
                      std::optional<Vec2> newPosition)
        : m_subgraphId(subgraphId),
          m_peerPortId(peerPortId),
          m_oldSavedPosition(oldSavedPosition),
          m_newPosition(newPosition) {}

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{false, true}; }
    std::string getDescription() const override {
        return m_newPosition.has_value()
            ? ("Move Boundary Portal (Port ID " + std::to_string(m_peerPortId) + ")")
            : ("Clear Boundary Portal Position (Port ID " + std::to_string(m_peerPortId) + ")");
    }
};

class RenameSubgraphCommand : public Command {
private:
    uint64_t m_subgraphId = kRootSubgraphId;
    std::string m_oldName;
    std::string m_newName;
public:
    RenameSubgraphCommand(uint64_t subgraphId, std::string oldName, std::string newName)
        : m_subgraphId(subgraphId), m_oldName(std::move(oldName)), m_newName(std::move(newName)) {}

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{false, false}; }
    std::string getDescription() const override {
        return "Rename Subgraph: '" + m_oldName + "' -> '" + m_newName + "'";
    }
};

class SetSubgraphStyleCommand : public Command {
private:
    uint64_t m_subgraphId = kRootSubgraphId;
    std::optional<std::string> m_oldAccentColor;
    std::optional<std::string> m_newAccentColor;
    std::optional<SubgraphIconSpec> m_oldIcon;
    std::optional<SubgraphIconSpec> m_newIcon;
    std::optional<bool> m_oldHideUnwiredPins;
    std::optional<bool> m_newHideUnwiredPins;
public:
    SetSubgraphStyleCommand(uint64_t subgraphId,
                            std::optional<std::string> oldAccentColor,
                            std::optional<std::string> newAccentColor,
                            std::optional<SubgraphIconSpec> oldIcon = std::nullopt,
                            std::optional<SubgraphIconSpec> newIcon = std::nullopt,
                            std::optional<bool> oldHideUnwiredPins = std::nullopt,
                            std::optional<bool> newHideUnwiredPins = std::nullopt)
        : m_subgraphId(subgraphId),
          m_oldAccentColor(std::move(oldAccentColor)),
          m_newAccentColor(std::move(newAccentColor)),
          m_oldIcon(std::move(oldIcon)),
          m_newIcon(std::move(newIcon)),
          m_oldHideUnwiredPins(oldHideUnwiredPins),
          m_newHideUnwiredPins(newHideUnwiredPins) {}

    static std::unique_ptr<SetSubgraphStyleCommand> accentColor(
        uint64_t subgraphId, std::string oldColor, std::string newColor) {
        return std::make_unique<SetSubgraphStyleCommand>(
            subgraphId, std::move(oldColor), std::move(newColor));
    }

    static std::unique_ptr<SetSubgraphStyleCommand> icon(
        uint64_t subgraphId, SubgraphIconSpec oldIcon, SubgraphIconSpec newIcon) {
        return std::make_unique<SetSubgraphStyleCommand>(
            subgraphId, std::nullopt, std::nullopt, std::move(oldIcon), std::move(newIcon));
    }

    static std::unique_ptr<SetSubgraphStyleCommand> hideUnwiredPins(
        uint64_t subgraphId, bool oldHide, bool newHide) {
        return std::make_unique<SetSubgraphStyleCommand>(
            subgraphId, std::nullopt, std::nullopt, std::nullopt, std::nullopt, oldHide, newHide);
    }

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{false, true}; }
    std::string getDescription() const override {
        return "Update Subgraph Style (ID " + std::to_string(m_subgraphId) + ")";
    }
};

class ToggleSubgraphMutedCommand : public Command {
private:
    uint64_t m_subgraphId = kRootSubgraphId;
    bool m_oldMuted = false;
    bool m_newMuted = false;
public:
    ToggleSubgraphMutedCommand(uint64_t subgraphId, bool oldMuted, bool newMuted)
        : m_subgraphId(subgraphId), m_oldMuted(oldMuted), m_newMuted(newMuted) {}

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, false}; }
    std::string getDescription() const override {
        return std::string(m_newMuted ? "Mute" : "Unmute") + " Subgraph ID " + std::to_string(m_subgraphId);
    }
};

class SetCrossingWaypointsCommand : public Command {
private:
    CrossingWaypointKey m_key;
    std::optional<CrossingWaypointData> m_oldData;
    std::optional<CrossingWaypointData> m_newData;
public:
    SetCrossingWaypointsCommand(CrossingWaypointKey key,
                                std::optional<CrossingWaypointData> oldData,
                                std::optional<CrossingWaypointData> newData)
        : m_key(std::move(key)), m_oldData(std::move(oldData)), m_newData(std::move(newData)) {}

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{false, false}; }
    std::string getDescription() const override {
        return "Update Crossing Link Waypoints";
    }
};

class ChangeMachineCommand : public Command {
private:
    uint64_t nodeId;
    std::string oldMachine;
    std::string newMachine;

    Node m_beforeNode;
    std::vector<Port> m_beforePorts;
    std::vector<Connection> m_beforeConnections;
    std::unordered_map<std::string, uint64_t> m_addedPortIds;
    bool m_executed = false;
public:
    ChangeMachineCommand(uint64_t nodeId, std::string oldMachine, std::string newMachine)
        : nodeId(nodeId), oldMachine(std::move(oldMachine)), newMachine(std::move(newMachine)) {
    }

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, false}; }
    std::string getDescription() const override {
        return "Change Machine: Node ID " + std::to_string(nodeId) +
               " from " + oldMachine + " to " + newMachine;
    }
};

class ChangeRecipeCommand : public Command {
private:
    uint64_t nodeId;
    std::string oldRecipe;
    std::string newRecipe;
    std::string preferredMachine;

    Node m_beforeNode;
    std::vector<Port> m_beforePorts;
    std::vector<Connection> m_beforeConnections;
    std::vector<std::pair<CrossingWaypointKey, CrossingWaypointData>> m_beforeCrossingWaypoints;
    std::unordered_map<std::string, uint64_t> m_addedPortIds;
    ReplaceRecipeResult m_lastResult;
    bool m_executed = false;
public:
    ChangeRecipeCommand(uint64_t nodeId, std::string oldRecipe, std::string newRecipe,
                        std::string preferredMachine = {})
        : nodeId(nodeId),
          oldRecipe(std::move(oldRecipe)),
          newRecipe(std::move(newRecipe)),
          preferredMachine(std::move(preferredMachine)) {
    }

    const ReplaceRecipeResult& getLastResult() const { return m_lastResult; }

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, true}; }
    std::string getDescription() const override {
        return "Change Recipe: Node ID " + std::to_string(nodeId) +
               " from " + oldRecipe + " to " + newRecipe;
    }
};

class SetGlobalParamCommand : public Command {
private:
    struct ClearTag {};
    struct FormulaTag {};

    std::string paramId;
    bool isFormulaEdit = false;
    std::optional<gamedata::ParamValue> oldValue;
    std::optional<gamedata::ParamValue> newValue;
    std::optional<std::string> oldFormula;
    std::optional<std::string> newFormula;

    SetGlobalParamCommand(ClearTag,
                          std::string paramId,
                          std::optional<gamedata::ParamValue> oldValue,
                          std::optional<std::string> oldFormula)
        : paramId(std::move(paramId)),
          isFormulaEdit(oldFormula.has_value()),
          oldValue(std::move(oldValue)),
          newValue(std::nullopt),
          oldFormula(std::move(oldFormula)),
          newFormula(std::nullopt) {
    }

    SetGlobalParamCommand(FormulaTag,
                          std::string paramId,
                          std::optional<std::string> oldFormula,
                          std::optional<std::string> newFormula)
        : paramId(std::move(paramId)),
          isFormulaEdit(true),
          oldFormula(std::move(oldFormula)),
          newFormula(std::move(newFormula)) {
    }
public:
    SetGlobalParamCommand(std::string paramId,
                          std::optional<gamedata::ParamValue> oldValue,
                          gamedata::ParamValue newValue)
        : paramId(std::move(paramId)),
          oldValue(std::move(oldValue)),
          newValue(std::move(newValue)) {
    }

    SetGlobalParamCommand(std::string paramId,
                          gamedata::ParamValue oldValue,
                          gamedata::ParamValue newValue)
        : paramId(std::move(paramId)),
          oldValue(std::move(oldValue)),
          newValue(std::move(newValue)) {
    }

    static std::unique_ptr<SetGlobalParamCommand> forFormula(
        std::string paramId,
        std::optional<std::string> oldFormula,
        std::optional<std::string> newFormula) {
        return std::unique_ptr<SetGlobalParamCommand>(
            new SetGlobalParamCommand(FormulaTag{}, std::move(paramId),
                                      std::move(oldFormula), std::move(newFormula)));
    }

    static std::unique_ptr<SetGlobalParamCommand> createClear(
        std::string paramId,
        std::optional<gamedata::ParamValue> oldValue,
        std::optional<std::string> oldFormula = std::nullopt) {
        return std::unique_ptr<SetGlobalParamCommand>(
            new SetGlobalParamCommand(ClearTag{}, std::move(paramId),
                                      std::move(oldValue), std::move(oldFormula)));
    }

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, false}; }
    std::string getDescription() const override {
        const bool isSetting = isFormulaEdit ? newFormula.has_value() : newValue.has_value();
        return isSetting
            ? ("Set Global Parameter '" + paramId + "'")
            : ("Reset Global Parameter '" + paramId + "'");
    }
};

class SetRateUnitCommand : public Command {
private:
    gamedata::RateUnit oldUnit;
    gamedata::RateUnit newUnit;
public:
    SetRateUnitCommand(gamedata::RateUnit oldUnit, gamedata::RateUnit newUnit)
        : oldUnit(oldUnit), newUnit(newUnit) {
    }

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{false, false}; }
    std::string getDescription() const override {
        return std::string("Set Rate Unit: ") + gamedata::rateUnitToString(oldUnit) +
               " -> " + gamedata::rateUnitToString(newUnit);
    }
};

class SetDisplayPrecisionCommand : public Command {
private:
    numfmt::DisplayPrecision oldPrecision;
    numfmt::DisplayPrecision newPrecision;
public:
    SetDisplayPrecisionCommand(numfmt::DisplayPrecision oldPrecision, numfmt::DisplayPrecision newPrecision)
        : oldPrecision(oldPrecision), newPrecision(newPrecision) {
    }

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{false, false}; }
    std::string getDescription() const override {
        return std::string("Set Display Precision: ") + numfmt::displayPrecisionLabel(oldPrecision) +
               " -> " + numfmt::displayPrecisionLabel(newPrecision);
    }
};

class SetNodeLocalOnlyCommand : public Command {
private:
    uint64_t m_nodeId = 0;
    bool m_oldLocalOnly = false;
    bool m_newLocalOnly = false;
public:
    SetNodeLocalOnlyCommand(uint64_t nodeId, bool oldLocalOnly, bool newLocalOnly)
        : m_nodeId(nodeId), m_oldLocalOnly(oldLocalOnly), m_newLocalOnly(newLocalOnly) {}

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{false, true}; }
    std::string getDescription() const override {
        return m_newLocalOnly ? "Mark Terminal Local Only" : "Expose Terminal as Subgraph Pin";
    }
};

// Atomically replaces one internal virtual terminal stub (ResourceSource/ResourceSink) with
// a real external port, OR replaces an Export stub + Import stub pair across two subgraphs,
// rewiring all internal connections directly and restoring exact IDs/constraints/waypoints on undo.
class ReplaceVirtualStubCommand : public Command {
private:
    struct SavedStub {
        Node node;
        std::vector<Port> ports;
        std::vector<Connection> connections;
    };

    bool m_dualStubMode = false;
    uint64_t m_primaryStubNodeId = 0;   // Single mode: stub node; Dual mode: Export (ResourceSink) stub
    uint64_t m_secondaryStubNodeId = 0; // Dual mode: Import (ResourceSource) stub
    uint64_t m_externalPortId = 0;      // Single mode: external real port

    std::vector<SavedStub> m_savedStubs;
    std::vector<Connection> m_createdConnections;
    std::vector<std::pair<CrossingWaypointKey, CrossingWaypointData>> m_removedCrossingWaypoints;
    bool m_executed = false;
    bool m_hasChanges = false;

public:
    ReplaceVirtualStubCommand(uint64_t stubNodeId, uint64_t externalPortId)
        : m_dualStubMode(false),
          m_primaryStubNodeId(stubNodeId),
          m_externalPortId(externalPortId) {}

    static std::unique_ptr<ReplaceVirtualStubCommand> forStubPair(
        uint64_t exportStubNodeId,
        uint64_t importStubNodeId) {
        auto cmd = std::make_unique<ReplaceVirtualStubCommand>(exportStubNodeId, 0);
        cmd->m_dualStubMode = true;
        cmd->m_secondaryStubNodeId = importStubNodeId;
        return cmd;
    }

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, true}; }
    std::string getDescription() const override {
        return m_dualStubMode ? "Connect Subgraph Stubs" : "Replace Virtual Terminal Stub";
    }
    const std::vector<Connection>& getCreatedConnections() const { return m_createdConnections; }
};

// Detaches a Boundary Portal inside `subgraphId` into a local virtual Import/Export terminal
// at the portal's canvas position, preserving all internal fan-out/fan-in wires (undoable).
class DetachPortalToVirtualTerminalCommand : public Command {
private:
    uint64_t m_subgraphId = kRootSubgraphId;
    uint64_t m_peerPortId = 0;
    Vec2 m_spawnPos{0.0f, 0.0f};

    std::vector<Connection> m_removedConnections;
    std::optional<Vec2> m_oldSavedPortalPos;
    std::vector<std::pair<CrossingWaypointKey, CrossingWaypointData>> m_removedCrossingWaypoints;

    Node m_createdNode;
    std::vector<Port> m_createdPorts;
    std::vector<Connection> m_createdConnections;
    bool m_executed = false;
    bool m_hasChanges = false;

public:
    DetachPortalToVirtualTerminalCommand(uint64_t subgraphId, uint64_t peerPortId, const Vec2& spawnPos)
        : m_subgraphId(subgraphId), m_peerPortId(peerPortId), m_spawnPos(spawnPos) {}

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, true}; }
    std::string getDescription() const override { return "Detach Portal to Local Terminal"; }
    uint64_t getCreatedTerminalNodeId() const { return m_hasChanges ? m_createdNode.id : static_cast<uint64_t>(-1); }
};

// Places a synthesized ProductionGenerator preview graph into `targetSubgraphId` as either
// flat nodes or wrapped inside a new smart-named Subgraph Card, with single-step exact-ID undo/redo.
class PlaceGeneratedGraphCommand : public Command {
private:
    uint64_t m_targetSubgraphId = kRootSubgraphId;
    bool m_wrapAsSubgraph = false;
    std::optional<Vec2> m_anchorOverride;
    std::string m_subgraphName;
    NodeDensity m_layoutDensity = NodeDensity::Default;

    // Immutable snapshot of the preview graph captured at construction
    std::vector<Node> m_srcNodes;
    std::unordered_map<uint64_t, Port> m_srcPorts;
    std::vector<Connection> m_srcConnections;
    Rect m_previewBounds{};

    // Realized graph objects for exact-ID Undo/Redo
    bool m_hasCreatedSubgraph = false;
    Subgraph m_createdSubgraph;
    std::vector<Node> m_createdNodes;
    std::unordered_multimap<uint64_t, Port> m_createdPorts;
    std::vector<Connection> m_createdConnections;
    std::vector<uint64_t> m_createdNodeIds;
    std::vector<uint64_t> m_createdTopLevelNodeIds;
    std::vector<uint64_t> m_createdConnectionIds;
    bool m_executed = false;
    bool m_hasChanges = false;

public:
    PlaceGeneratedGraphCommand(
        const FactoryGraph& previewGraph,
        uint64_t targetSubgraphId = kRootSubgraphId,
        bool wrapAsSubgraph = false,
        std::optional<Vec2> anchorOverride = std::nullopt,
        std::string subgraphNameOverride = {},
        NodeDensity layoutDensity = NodeDensity::Default);

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, true}; }
    std::string getDescription() const override {
        return m_wrapAsSubgraph
            ? ("Place Generated Subgraph: " + m_subgraphName)
            : ("Place Generated Line (" + std::to_string(m_srcNodes.size()) + " nodes)");
    }

    uint64_t getCreatedSubgraphId() const {
        return (m_hasChanges && m_hasCreatedSubgraph) ? m_createdSubgraph.id : kRootSubgraphId;
    }
    const std::vector<uint64_t>& getCreatedNodeIds() const { return m_createdNodeIds; }
    const std::vector<uint64_t>& getCreatedTopLevelNodeIds() const { return m_createdTopLevelNodeIds; }
    const std::vector<uint64_t>& getCreatedConnectionIds() const { return m_createdConnectionIds; }
};

class UndoRedoManager {
private:
    std::vector<std::unique_ptr<Command>> undoStack;
    std::vector<std::unique_ptr<Command>> redoStack;
    size_t maxHistorySize;
public:
    explicit UndoRedoManager(size_t maxSize = 100) : maxHistorySize(maxSize) {}

    void executeCommand(std::unique_ptr<Command> command, FactoryGraph& graph);
    bool canUndo() const { return !undoStack.empty(); }
    bool canRedo() const { return !redoStack.empty(); }
    void clear() { undoStack.clear(); redoStack.clear(); }

    void undo(FactoryGraph& graph);
    void redo(FactoryGraph& graph);

    const Command* getCommandToUndo() const {
        return undoStack.empty() ? nullptr : undoStack.back().get();
    }
    const Command* getCommandToRedo() const {
        return redoStack.empty() ? nullptr : redoStack.back().get();
    }

    std::string getUndoDescription() const {
        return undoStack.empty() ? "" : undoStack.back()->getDescription();
    }

    std::string getRedoDescription() const {
        return redoStack.empty() ? "" : redoStack.back()->getDescription();
    }

    size_t getUndoStackSize() const { return undoStack.size(); }
    size_t getRedoStackSize() const { return redoStack.size(); }

private:
    void trimUndoStack();
};

#endif //UNDOREDOSYSTEM_H

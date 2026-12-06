#ifndef UNDOREDOSYSTEM_H
#define UNDOREDOSYSTEM_H
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/CopyBuffer.h"
#include "common/NumberFormat.h"
#include "core/data/GameDataV4.h"
#include "core/graph/GraphMath.h"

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
    Vec2 position;

    Node nodeData;
    std::vector<Port> ports_data;
    Connection connectionData;
    bool executed;
public:
    AddNodeCommand(std::string name, std::string recipeKey, uint64_t fromPort, const Vec2& pos,
                   std::string machineKey = {})
        : nodeName(std::move(name)),
          recipeKey(std::move(recipeKey)),
          machineKey(std::move(machineKey)),
          fromPort(fromPort),
          position(pos),
          nodeData(),
          connectionData(-1, -1, -1, ""),
          executed(false) {
    }
    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, true}; }
    std::string getDescription() const override { return "Add Node: " + nodeName; }
};

class AddVirtualNodeCommand : public Command {
private:
    NodeKind kind;
    std::string resourceKey;
    std::string nodeName;
    uint64_t fromPort;
    Vec2 position;

    Node nodeData;
    std::vector<Port> ports_data;
    Connection connectionData;
    bool executed;
public:
    AddVirtualNodeCommand(NodeKind kind, std::string resourceKey, uint64_t fromPort, const Vec2& pos,
                          std::string name = {})
        : kind(kind),
          resourceKey(std::move(resourceKey)),
          nodeName(std::move(name)),
          fromPort(fromPort),
          position(pos),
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

class PasteCommand : public Command {
private:
    CopyBuffer copy_buffer;
    bool mapExternalConnections;
    std::optional<Vec2> pasteAnchor;

    std::vector<Node> pastedNodes;
    std::unordered_multimap<uint64_t, Port> pastedPorts;
    std::vector<Connection> pastedConnections;
    bool executed;
public:
    PasteCommand(CopyBuffer copy_buffer, bool map_external_connections,
                 std::optional<Vec2> paste_anchor = std::nullopt)
        : copy_buffer(std::move(copy_buffer)),
          mapExternalConnections(map_external_connections),
          pasteAnchor(paste_anchor),
          executed(false) {
    }

    void execute(FactoryGraph& graph) override;
    void undo(FactoryGraph& graph) override;
    CommandFlags getFlags() const override { return CommandFlags{true, true}; }
    std::string getDescription() const override {
        return "Pasted " + std::to_string(copy_buffer.nodes.size()) + " nodes";
    }
    const std::vector<Node>& getPastedNodes() const { return pastedNodes; }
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

struct NodeMoveSpec {
    uint64_t nodeId = 0;
    Vec2 oldPosition{};
    Vec2 newPosition{};
};

// Builds a MoveNodeCommand or CompositeCommand moving the specified nodes and
// co-translating waypoints on every connection whose both endpoint nodes are moved.
std::unique_ptr<Command> buildMoveNodesWithWaypointsCommand(
    const FactoryGraph& graph,
    const std::vector<NodeMoveSpec>& moves,
    const std::unordered_map<uint64_t, std::vector<Vec2>>* initialWaypointsOverride = nullptr);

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

    Node m_beforeNode;
    std::vector<Port> m_beforePorts;
    std::vector<Connection> m_beforeConnections;
    std::unordered_map<std::string, uint64_t> m_addedPortIds;
    bool m_executed = false;
public:
    ChangeRecipeCommand(uint64_t nodeId, std::string oldRecipe, std::string newRecipe)
        : nodeId(nodeId), oldRecipe(std::move(oldRecipe)), newRecipe(std::move(newRecipe)) {
    }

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

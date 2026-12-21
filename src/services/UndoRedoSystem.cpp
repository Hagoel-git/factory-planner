#include "UndoRedoSystem.h"
#include "imgui_node_editor.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/NodeLayout.h"
#include "core/graph/ProductionGenerator.h"
#include "core/graph/SubgraphView.h"
#include "common/IdUtils.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <unordered_set>
#include <absl/log/log.h>

namespace ed = ax::NodeEditor;

void UndoRedoManager::executeCommand(std::unique_ptr<Command> command, FactoryGraph& graph) {
    VLOG(2) << "Executing command: " << command->getDescription();
    command->execute(graph);
    undoStack.push_back(std::move(command));
    redoStack.clear();
    trimUndoStack();
}

void UndoRedoManager::undo(FactoryGraph& graph) {
    if (undoStack.empty()) return;

    auto command = std::move(undoStack.back());
    undoStack.pop_back();
    VLOG(2) << "Undoing command: " << command->getDescription();
    command->undo(graph);

    redoStack.push_back(std::move(command));
}

void UndoRedoManager::redo(FactoryGraph& graph) {
    if (redoStack.empty()) return;

    auto command = std::move(redoStack.back());
    redoStack.pop_back();
    VLOG(2) << "Redoing command: " << command->getDescription();
    command->execute(graph);

    undoStack.push_back(std::move(command));
}

void UndoRedoManager::trimUndoStack() {
    while (undoStack.size() > maxHistorySize) {
        undoStack.erase(undoStack.begin());
    }
}

void AddNodeCommand::execute(FactoryGraph& graph) {
    if (!executed) {
        uint64_t newNodeId = graph.addNode(nodeName, recipeKey, machineKey);
        if (subgraphId != kRootSubgraphId && graph.getSubgraph(subgraphId) != nullptr) {
            graph.setNodeSubgraph(newNodeId, subgraphId);
        }
        graph.setNodePosition(newNodeId, position);

        connectionData = Connection(-1, -1, -1, "");
        extraConnectionsData.clear();
        auto connectToTargetPort = [&](uint64_t targetPortId, bool isPrimary) {
            if (targetPortId == static_cast<uint64_t>(-1)) return;
            Port* targetPortPtr = graph.getPort(targetPortId);
            Node* newNodePtr = graph.getNode(newNodeId);
            if (!targetPortPtr || !newNodePtr) return;
            const bool targetIsInput = graph.isInputPort(targetPortPtr->id);
            const auto& portsOnNewNode = targetIsInput
                                             ? newNodePtr->output_ports
                                             : newNodePtr->input_ports;
            for (uint64_t new_port_id : portsOnNewNode) {
                Port* newPortPtr = graph.getPort(new_port_id);
                if (newPortPtr && newPortPtr->active &&
                    newPortPtr->resource_key == targetPortPtr->resource_key) {
                    const uint64_t source_id = targetIsInput ? new_port_id : targetPortId;
                    const uint64_t target_id = targetIsInput ? targetPortId : new_port_id;
                    if (!graph.connectionExists(source_id, target_id)) {
                        const uint64_t newConnId = graph.addConnection(source_id, target_id);
                        if (newConnId != static_cast<uint64_t>(-1)) {
                            if (auto conn = graph.getConnection(newConnId)) {
                                if (isPrimary) {
                                    connectionData = *conn;
                                } else {
                                    extraConnectionsData.push_back(*conn);
                                }
                            }
                        }
                    }
                    break;
                }
            }
        };
        connectToTargetPort(fromPort, /*isPrimary=*/true);
        for (uint64_t extraPid : extraConnectPorts) {
            if (extraPid != fromPort) {
                connectToTargetPort(extraPid, /*isPrimary=*/false);
            }
        }
        auto node = graph.getNode(newNodeId);
        if (node) {
            nodeData = *node;
        }
        for (uint64_t port_id : nodeData.input_ports) {
            auto port = graph.getPort(port_id);
            if (port) {
                ports_data.push_back(*port);
            }
        }
        for (uint64_t port_id : nodeData.output_ports) {
            auto port = graph.getPort(port_id);
            if (port) {
                ports_data.push_back(*port);
            }
        }
        executed = true;
    } else {
        graph.restoreNode(nodeData, ports_data);
        if (connectionData.from_port != static_cast<uint64_t>(-1) &&
            connectionData.to_port != static_cast<uint64_t>(-1)) {
            graph.restoreConnection(connectionData);
        }
        for (const Connection& extraConn : extraConnectionsData) {
            if (extraConn.from_port != static_cast<uint64_t>(-1) &&
                extraConn.to_port != static_cast<uint64_t>(-1)) {
                graph.restoreConnection(extraConn);
            }
        }
    }
}

void AddNodeCommand::undo(FactoryGraph& graph) {
    if (!executed) return;
    graph.removeNode(nodeData.id);
}

void AddVirtualNodeCommand::execute(FactoryGraph& graph) {
    if (!executed) {
        const uint64_t newNodeId = graph.addVirtualNode(kind, resourceKey, nodeName);
        if (newNodeId == static_cast<uint64_t>(-1)) {
            return;
        }
        if (subgraphId != kRootSubgraphId && graph.getSubgraph(subgraphId) != nullptr) {
            graph.setNodeSubgraph(newNodeId, subgraphId);
        }
        graph.setNodePosition(newNodeId, position);

        connectionData = Connection(-1, -1, -1, "");
        extraConnectionsData.clear();
        auto connectToTargetPort = [&](uint64_t targetPortId, bool isPrimary) {
            if (targetPortId == static_cast<uint64_t>(-1)) return;
            Port* targetPortPtr = graph.getPort(targetPortId);
            Node* newNodePtr = graph.getNode(newNodeId);
            if (!targetPortPtr || !newNodePtr) return;
            const bool targetIsInput = graph.isInputPort(targetPortPtr->id);
            const auto& portsOnNewNode = (kind == NodeKind::ResourceSource)
                                             ? newNodePtr->output_ports
                                             : newNodePtr->input_ports;
            if (!portsOnNewNode.empty()) {
                const uint64_t newPortId = portsOnNewNode.front();
                const uint64_t sourceId = targetIsInput ? newPortId : targetPortId;
                const uint64_t targetId = targetIsInput ? targetPortId : newPortId;
                if (!graph.connectionExists(sourceId, targetId)) {
                    const uint64_t newConnId = graph.addConnection(sourceId, targetId);
                    if (newConnId != static_cast<uint64_t>(-1)) {
                        if (Connection* conn = graph.getConnection(newConnId)) {
                            if (isPrimary) {
                                connectionData = *conn;
                            } else {
                                extraConnectionsData.push_back(*conn);
                            }
                        }
                    }
                }
            }
        };
        connectToTargetPort(fromPort, /*isPrimary=*/true);
        for (uint64_t extraPid : extraConnectPorts) {
            if (extraPid != fromPort) {
                connectToTargetPort(extraPid, /*isPrimary=*/false);
            }
        }

        if (Node* node = graph.getNode(newNodeId)) {
            nodeData = *node;
            nodeName = node->name;
        }
        ports_data.clear();
        for (uint64_t portId : nodeData.input_ports) {
            if (Port* port = graph.getPort(portId)) {
                ports_data.push_back(*port);
            }
        }
        for (uint64_t portId : nodeData.output_ports) {
            if (Port* port = graph.getPort(portId)) {
                ports_data.push_back(*port);
            }
        }
        executed = true;
    } else {
        graph.restoreNode(nodeData, ports_data);
        if (connectionData.from_port != static_cast<uint64_t>(-1) &&
            connectionData.to_port != static_cast<uint64_t>(-1)) {
            graph.restoreConnection(connectionData);
        }
        for (const Connection& extraConn : extraConnectionsData) {
            if (extraConn.from_port != static_cast<uint64_t>(-1) &&
                extraConn.to_port != static_cast<uint64_t>(-1)) {
                graph.restoreConnection(extraConn);
            }
        }
    }
}

void AddVirtualNodeCommand::undo(FactoryGraph& graph) {
    if (!executed) return;
    graph.removeNode(nodeData.id);
}

void RemoveNodeCommand::execute(FactoryGraph& graph) {
    if (!executed) {
        Node* node = graph.getNode(id);
        if (!node) return;
        nodeData = *node;
        nodeName = node->name;
        ports_data.clear();
        connections_data.clear();
        std::unordered_set<uint64_t> recorded_connections;
        for (uint64_t port_id : nodeData.input_ports) {
            auto port = graph.getPort(port_id);
            if (port) {
                ports_data.push_back(*port);
            }
            for (const auto& conn : graph.getConnectionsForPort(port_id)) {
                if (conn && recorded_connections.insert(conn->id).second) {
                    connections_data.push_back(*conn);
                }
            }
        }
        for (uint64_t port_id : nodeData.output_ports) {
            auto port = graph.getPort(port_id);
            if (port) {
                ports_data.push_back(*port);
            }
            for (const auto& conn : graph.getConnectionsForPort(port_id)) {
                if (conn && recorded_connections.insert(conn->id).second) {
                    connections_data.push_back(*conn);
                }
            }
        }

        graph.removeNode(id);
        executed = true;
    } else {
        graph.removeNode(id);
    }
}

void RemoveNodeCommand::undo(FactoryGraph& graph) {
    if (!executed) return;
    graph.restoreNode(nodeData, ports_data);

    for (const auto& conn : connections_data) {
        graph.restoreConnection(conn);
    }
}

void AddConnectionCommand::execute(FactoryGraph& graph) {
    if (!executed) {
        uint64_t connId = graph.addConnection(fromPort, toPort);
        if (connId != static_cast<uint64_t>(-1)) {
            auto conn = graph.getConnection(connId);
            if (conn) {
                connectionData = *conn;
            }
        }
        executed = true;
    } else {
        if (connectionData.from_port != static_cast<uint64_t>(-1) &&
            connectionData.to_port != static_cast<uint64_t>(-1)) {
            graph.restoreConnection(connectionData);
        }
    }
}

void AddConnectionCommand::undo(FactoryGraph& graph) {
    if (connectionData.from_port != static_cast<uint64_t>(-1) &&
        connectionData.to_port != static_cast<uint64_t>(-1)) {
        graph.removeConnection(fromPort, toPort);
    }
}

void RemoveConnectionCommand::execute(FactoryGraph& graph) {
    Connection* conn = graph.getConnection(fromPort, toPort);
    if (conn != nullptr) {
        connectionData = *conn;
        graph.removeConnection(fromPort, toPort);
    }
}

void RemoveConnectionCommand::undo(FactoryGraph& graph) {
    if (connectionData.from_port != static_cast<uint64_t>(-1) &&
        connectionData.to_port != static_cast<uint64_t>(-1)) {
        graph.restoreConnection(connectionData);
    }
}

void ChangeNodeParamCommand::execute(FactoryGraph& graph) {
    if (isFormulaEdit) {
        graph.setNodeParamExpr(nodeId, paramId, newFormula);
        return;
    }
    graph.setNodeParam(nodeId, paramId, newValue);
}

void ChangeNodeParamCommand::undo(FactoryGraph& graph) {
    if (isFormulaEdit) {
        graph.setNodeParamExpr(nodeId, paramId, oldFormula);
        return;
    }
    if (oldValue.has_value()) {
        graph.setNodeParam(nodeId, paramId, *oldValue);
    } else {
        if (Node* node = graph.getNode(nodeId)) {
            node->params.erase(paramId);
            node->param_exprs.erase(paramId);
            node->param_expr_errors.erase(paramId);
            graph.evaluateNode(nodeId);
        }
    }
}

void SetPortConstraintCommand::execute(FactoryGraph& graph) {
    if (isFormulaEdit) {
        if (hasModeChange) {
            graph.setPortConstraintExpr(portId, newExpr, newUnit, newMode);
        } else {
            graph.setPortConstraintExpr(portId, newExpr, newUnit);
        }
        return;
    }
    if (hasModeChange) {
        graph.setPortConstraint(portId, newConstraint, newMode);
    } else {
        graph.setPortConstraint(portId, newConstraint);
    }
}

void SetPortConstraintCommand::undo(FactoryGraph& graph) {
    if (isFormulaEdit) {
        if (hasModeChange) {
            graph.setPortConstraintExpr(portId, oldExpr, oldUnit, oldMode);
        } else {
            graph.setPortConstraintExpr(portId, oldExpr, oldUnit);
        }
        return;
    }
    if (hasModeChange) {
        graph.setPortConstraint(portId, oldConstraint, oldMode);
    } else {
        graph.setPortConstraint(portId, oldConstraint);
    }
}

void SetPortConstraintModeCommand::execute(FactoryGraph& graph) {
    graph.setPortConstraintMode(portId, newMode);
}

void SetPortConstraintModeCommand::undo(FactoryGraph& graph) {
    graph.setPortConstraintMode(portId, oldMode);
}

void SetNodeMachineConstraintCommand::execute(FactoryGraph& graph) {
    if (hasModeChange) {
        graph.setNodeMachineConstraintExpr(nodeId, newExpr, newMode);
    } else {
        graph.setNodeMachineConstraintExpr(nodeId, newExpr);
    }
}

void SetNodeMachineConstraintCommand::undo(FactoryGraph& graph) {
    if (hasModeChange) {
        graph.setNodeMachineConstraintExpr(nodeId, oldExpr, oldMode);
    } else {
        graph.setNodeMachineConstraintExpr(nodeId, oldExpr);
    }
}

void ToggleNodeMutedCommand::execute(FactoryGraph& graph) {
    graph.setNodeMuted(nodeId, newMuted);
}

void ToggleNodeMutedCommand::undo(FactoryGraph& graph) {
    graph.setNodeMuted(nodeId, oldMuted);
}

void MoveNodeCommand::execute(FactoryGraph& graph) {
    graph.setNodePosition(nodeId, newPosition);
}

void MoveNodeCommand::undo(FactoryGraph& graph) {
    graph.setNodePosition(nodeId, oldPosition);
}

void AddWaypointCommand::execute(FactoryGraph& graph) {
    if (!capturedOldLabel) {
        if (const Connection* conn = graph.getConnection(connId)) {
            oldLabelWaypointIndex = conn->label_waypoint_index;
        }
        capturedOldLabel = true;
    }
    graph.insertConnectionWaypoint(connId, insertIndex, position, asLabelWaypoint);
}

void AddWaypointCommand::undo(FactoryGraph& graph) {
    graph.removeConnectionWaypoint(connId, insertIndex);
    graph.setConnectionLabelWaypoint(connId, oldLabelWaypointIndex);
}

void MoveWaypointCommand::execute(FactoryGraph& graph) {
    graph.moveConnectionWaypoint(connId, index, newPosition);
}

void MoveWaypointCommand::undo(FactoryGraph& graph) {
    graph.moveConnectionWaypoint(connId, index, oldPosition);
}

void RemoveWaypointCommand::execute(FactoryGraph& graph) {
    if (!capturedOldLabel) {
        if (const Connection* conn = graph.getConnection(connId)) {
            oldLabelWaypointIndex = conn->label_waypoint_index;
        }
        capturedOldLabel = true;
    }
    graph.removeConnectionWaypoint(connId, index);
}

void RemoveWaypointCommand::undo(FactoryGraph& graph) {
    graph.insertConnectionWaypoint(connId, index, oldPosition, false);
    graph.setConnectionLabelWaypoint(connId, oldLabelWaypointIndex);
}

void ClearWaypointsCommand::execute(FactoryGraph& graph) {
    if (!capturedOldLabel) {
        if (const Connection* conn = graph.getConnection(connId)) {
            oldLabelWaypointIndex = conn->label_waypoint_index;
        }
        capturedOldLabel = true;
    }
    graph.clearConnectionWaypoints(connId);
}

void ClearWaypointsCommand::undo(FactoryGraph& graph) {
    graph.setConnectionWaypoints(connId, oldWaypoints);
    graph.setConnectionLabelWaypoint(connId, oldLabelWaypointIndex);
}

void SetConnectionWaypointsCommand::execute(FactoryGraph& graph) {
    graph.setConnectionWaypoints(connId, newWaypoints);
    graph.setConnectionLabelWaypoint(connId, newLabelWaypointIndex);
}

void SetConnectionWaypointsCommand::undo(FactoryGraph& graph) {
    graph.setConnectionWaypoints(connId, oldWaypoints);
    graph.setConnectionLabelWaypoint(connId, oldLabelWaypointIndex);
}

std::unique_ptr<Command> buildMoveNodesWithWaypointsCommand(
    const FactoryGraph& graph,
    const std::vector<NodeMoveSpec>& moves,
    const std::unordered_map<uint64_t, std::vector<Vec2>>* initialWaypointsOverride) {
    std::unordered_map<uint64_t, Vec2> nodeDeltas;
    std::vector<std::unique_ptr<MoveNodeCommand>> nodeCmds;
    nodeCmds.reserve(moves.size());
    nodeDeltas.reserve(moves.size());

    for (const auto& m : moves) {
        if (!graph.getNode(m.nodeId)) continue;
        if (!m.oldPosition.isFinite() || !m.newPosition.isFinite()) continue;
        if (m.oldPosition == m.newPosition) continue;
        nodeDeltas[m.nodeId] = m.newPosition - m.oldPosition;
        nodeCmds.push_back(std::make_unique<MoveNodeCommand>(m.nodeId, m.oldPosition, m.newPosition));
    }

    if (nodeCmds.empty()) {
        return nullptr;
    }

    std::vector<std::unique_ptr<MoveWaypointCommand>> wpCmds;
    for (const auto& conn : graph.getConnections()) {
        const Port* fromPort = graph.getPort(conn.from_port);
        const Port* toPort = graph.getPort(conn.to_port);
        if (!fromPort || !toPort) continue;

        auto fromIt = nodeDeltas.find(fromPort->node_id);
        auto toIt = nodeDeltas.find(toPort->node_id);
        if (fromIt == nodeDeltas.end() || toIt == nodeDeltas.end()) {
            continue;
        }

        const std::vector<Vec2>* baseWaypoints = &conn.waypoints;
        if (initialWaypointsOverride) {
            auto ovIt = initialWaypointsOverride->find(conn.id);
            if (ovIt != initialWaypointsOverride->end()) {
                baseWaypoints = &ovIt->second;
            }
        }
        if (baseWaypoints->empty()) continue;

        const Vec2 delta = (fromIt->second + toIt->second) * 0.5f;
        if (!delta.isFinite() || (delta.x == 0.0f && delta.y == 0.0f)) continue;

        for (size_t i = 0; i < baseWaypoints->size(); ++i) {
            const Vec2 oldWp = (*baseWaypoints)[i];
            const Vec2 newWp = oldWp + delta;
            if (oldWp.isFinite() && newWp.isFinite() && oldWp != newWp) {
                wpCmds.push_back(std::make_unique<MoveWaypointCommand>(conn.id, i, oldWp, newWp));
            }
        }
    }

    if (nodeCmds.size() == 1 && wpCmds.empty()) {
        return std::move(nodeCmds[0]);
    }

    auto composite = std::make_unique<CompositeCommand>("Move Nodes Command", CommandFlags{false, true});
    for (auto& nc : nodeCmds) {
        composite->addCommand(std::move(nc));
    }
    for (auto& wc : wpCmds) {
        composite->addCommand(std::move(wc));
    }
    return composite;
}

std::unique_ptr<Command> buildMoveCanvasItemsWithWaypointsCommand(
    const FactoryGraph& graph,
    uint64_t activeSubgraphId,
    const std::vector<NodeMoveSpec>& nodeMoves,
    const std::vector<SubgraphMoveSpec>& subgraphMoves,
    const std::vector<PortalMoveSpec>& portalMoves,
    const std::unordered_map<uint64_t, std::vector<Vec2>>* initialWaypointsOverride,
    const std::unordered_map<CrossingWaypointKey, CrossingWaypointData>* initialCrossingWaypointsOverride) {
    std::unordered_map<uint64_t, Vec2> nodeDeltas;
    std::unordered_map<uint64_t, Vec2> subgraphDeltas;
    std::unordered_map<uint64_t, Vec2> portalDeltas;
    std::vector<std::unique_ptr<Command>> moveCmds;
    moveCmds.reserve(nodeMoves.size() + subgraphMoves.size() + portalMoves.size());

    for (const auto& m : nodeMoves) {
        if (!graph.getNode(m.nodeId)) continue;
        if (!m.oldPosition.isFinite() || !m.newPosition.isFinite()) continue;
        if (m.oldPosition == m.newPosition) continue;
        nodeDeltas[m.nodeId] = m.newPosition - m.oldPosition;
        moveCmds.push_back(std::make_unique<MoveNodeCommand>(m.nodeId, m.oldPosition, m.newPosition));
    }

    for (const auto& sm : subgraphMoves) {
        if (!graph.getSubgraph(sm.subgraphId)) continue;
        if (!sm.oldPosition.isFinite() || !sm.newPosition.isFinite()) continue;
        if (sm.oldPosition == sm.newPosition) continue;
        subgraphDeltas[sm.subgraphId] = sm.newPosition - sm.oldPosition;
        moveCmds.push_back(std::make_unique<MoveSubgraphCommand>(sm.subgraphId, sm.oldPosition, sm.newPosition));
    }

    if (activeSubgraphId != kRootSubgraphId && graph.getSubgraph(activeSubgraphId) != nullptr) {
        for (const auto& pm : portalMoves) {
            if (!pm.oldEffectivePosition.isFinite() || !pm.newPosition.isFinite()) continue;
            if (pm.oldEffectivePosition == pm.newPosition &&
                pm.oldSavedPosition.has_value() && *pm.oldSavedPosition == pm.newPosition) {
                continue;
            }
            portalDeltas[pm.peerPortId] = pm.newPosition - pm.oldEffectivePosition;
            moveCmds.push_back(std::make_unique<MovePortalCommand>(
                activeSubgraphId, pm.peerPortId, pm.oldSavedPosition, pm.newPosition));
        }
    }

    if (moveCmds.empty()) {
        return nullptr;
    }

    // 1. Co-translate same-subgraph Connection::waypoints
    std::vector<std::unique_ptr<Command>> wpCmds;
    for (const auto& conn : graph.getConnections()) {
        const Port* fromPort = graph.getPort(conn.from_port);
        const Port* toPort = graph.getPort(conn.to_port);
        if (!fromPort || !toPort) continue;

        auto fromIt = nodeDeltas.find(fromPort->node_id);
        auto toIt = nodeDeltas.find(toPort->node_id);
        if (fromIt == nodeDeltas.end() || toIt == nodeDeltas.end()) {
            continue;
        }

        const std::vector<Vec2>* baseWaypoints = &conn.waypoints;
        if (initialWaypointsOverride) {
            auto ovIt = initialWaypointsOverride->find(conn.id);
            if (ovIt != initialWaypointsOverride->end()) {
                baseWaypoints = &ovIt->second;
            }
        }
        if (baseWaypoints->empty()) continue;

        const Vec2 delta = (fromIt->second + toIt->second) * 0.5f;
        if (!delta.isFinite() || (delta.x == 0.0f && delta.y == 0.0f)) continue;

        for (size_t i = 0; i < baseWaypoints->size(); ++i) {
            const Vec2 oldWp = (*baseWaypoints)[i];
            const Vec2 newWp = oldWp + delta;
            if (oldWp.isFinite() && newWp.isFinite() && oldWp != newWp) {
                wpCmds.push_back(std::make_unique<MoveWaypointCommand>(conn.id, i, oldWp, newWp));
            }
        }
    }

    // 2. Co-translate per-canvas CrossingWaypointData on activeSubgraphId
    auto endpointDelta = [&](const VisualEndpointKey& ep) -> std::optional<Vec2> {
        switch (ep.kind) {
            case VisualEndpointKind::RealPort: {
                const Port* p = graph.getPort(ep.id);
                if (!p) return std::nullopt;
                auto it = nodeDeltas.find(p->node_id);
                return (it != nodeDeltas.end()) ? std::optional<Vec2>(it->second) : std::nullopt;
            }
            case VisualEndpointKind::SubgraphProxyPin: {
                auto it = subgraphDeltas.find(ep.id);
                return (it != subgraphDeltas.end()) ? std::optional<Vec2>(it->second) : std::nullopt;
            }
            case VisualEndpointKind::BoundaryPortal: {
                auto it = portalDeltas.find(ep.id);
                return (it != portalDeltas.end()) ? std::optional<Vec2>(it->second) : std::nullopt;
            }
        }
        return std::nullopt;
    };

    const auto& allCrossing = graph.getAllCrossingWaypoints();
    for (const auto& [key, currentData] : allCrossing) {
        if (key.canvas_subgraph_id != activeSubgraphId) continue;
        const auto dFrom = endpointDelta(key.from);
        const auto dTo = endpointDelta(key.to);
        if (!dFrom.has_value() || !dTo.has_value()) continue;

        const CrossingWaypointData* baseData = &currentData;
        if (initialCrossingWaypointsOverride) {
            auto ovIt = initialCrossingWaypointsOverride->find(key);
            if (ovIt != initialCrossingWaypointsOverride->end()) {
                baseData = &ovIt->second;
            }
        }
        if (baseData->waypoints.empty()) continue;

        const Vec2 delta = (*dFrom + *dTo) * 0.5f;
        if (!delta.isFinite() || (delta.x == 0.0f && delta.y == 0.0f)) continue;

        CrossingWaypointData movedData = *baseData;
        for (Vec2& wp : movedData.waypoints) {
            if (wp.isFinite()) {
                wp = wp + delta;
            }
        }
        wpCmds.push_back(std::make_unique<SetCrossingWaypointsCommand>(
            key, *baseData, std::move(movedData)));
    }

    if (moveCmds.size() == 1 && wpCmds.empty()) {
        return std::move(moveCmds[0]);
    }

    auto composite = std::make_unique<CompositeCommand>("Move Items Command", CommandFlags{false, true});
    for (auto& mc : moveCmds) {
        composite->addCommand(std::move(mc));
    }
    for (auto& wc : wpCmds) {
        composite->addCommand(std::move(wc));
    }
    return composite;
}

CopyBuffer buildCopyBufferFromSelection(
    const FactoryGraph& graph,
    std::span<const uint64_t> selectedNodeIds,
    std::span<const uint64_t> selectedSubgraphIds) {
    CopyBuffer buf;
    buf.gameId = graph.getGameData().game.id;
    buf.gameName = graph.getGameData().game.name;

    // 1. Collect all selected subgraphs and their strict descendants
    for (uint64_t sgId : selectedSubgraphIds) {
        const Subgraph* sg = graph.getSubgraph(sgId);
        if (!sg) continue;
        buf.subgraphs[sgId] = *sg;
        for (uint64_t descId : graph.collectSubgraphDescendantSubgraphs(sgId)) {
            if (const Subgraph* desc = graph.getSubgraph(descId)) {
                buf.subgraphs[descId] = *desc;
            }
        }
    }

    // Root copied subgraphs are those in selectedSubgraphIds whose parent is not also in buf.subgraphs
    for (uint64_t sgId : selectedSubgraphIds) {
        auto it = buf.subgraphs.find(sgId);
        if (it != buf.subgraphs.end() && buf.subgraphs.find(it->second.parent_id) == buf.subgraphs.end()) {
            buf.rootCopiedSubgraphIds.insert(sgId);
        }
    }

    // 2. Collect all nodes (direct selected nodes + recursive descendants of selected subgraphs)
    std::unordered_set<uint64_t> allNodeIds;
    for (uint64_t nid : selectedNodeIds) {
        const Node* n = graph.getNode(nid);
        if (!n) continue;
        allNodeIds.insert(nid);
        if (buf.subgraphs.find(n->subgraph_id) == buf.subgraphs.end()) {
            buf.rootCopiedNodeIds.insert(nid);
        }
    }
    for (uint64_t sgId : buf.rootCopiedSubgraphIds) {
        for (uint64_t nid : graph.collectSubgraphDescendantNodes(sgId)) {
            allNodeIds.insert(nid);
        }
    }

    // 3. Copy nodes, ports, and touching connections
    for (uint64_t nid : allNodeIds) {
        const Node* node = graph.getNode(nid);
        if (!node) continue;
        Node copiedNode = *node;
        if (!copiedNode.position.isFinite()) {
            copiedNode.position = Vec2{0.0f, 0.0f};
        }
        buf.nodes[nid] = std::move(copiedNode);

        auto copyPortList = [&](const std::vector<uint64_t>& portIds) {
            for (uint64_t pid : portIds) {
                if (const Port* p = graph.getPort(pid)) {
                    buf.ports[pid] = *p;
                }
            }
        };
        copyPortList(node->input_ports);
        copyPortList(node->output_ports);
    }

    for (const Connection& conn : graph.getConnections()) {
        if (buf.ports.count(conn.from_port) > 0 || buf.ports.count(conn.to_port) > 0) {
            buf.connections.insert(conn);
        }
    }

    // 4. Copy internal crossing waypoints (inside copied subgraphs or between top-level copied items)
    std::unordered_set<uint64_t> touchingPortIds;
    for (const Connection& conn : buf.connections) {
        touchingPortIds.insert(conn.from_port);
        touchingPortIds.insert(conn.to_port);
    }

    auto endpointIsCopiedTopLevel = [&](const VisualEndpointKey& ep) -> bool {
        if (ep.kind == VisualEndpointKind::RealPort) {
            auto pIt = buf.ports.find(ep.id);
            return pIt != buf.ports.end() && buf.rootCopiedNodeIds.count(pIt->second.node_id) > 0;
        }
        if (ep.kind == VisualEndpointKind::SubgraphProxyPin) {
            return buf.rootCopiedSubgraphIds.count(ep.id) > 0;
        }
        return false;
    };

    auto endpointValidInsideCopiedSubgraph = [&](const VisualEndpointKey& ep) -> bool {
        if (ep.kind == VisualEndpointKind::RealPort) {
            return buf.ports.count(ep.id) > 0;
        }
        if (ep.kind == VisualEndpointKind::SubgraphProxyPin) {
            return buf.subgraphs.count(ep.id) > 0;
        }
        if (ep.kind == VisualEndpointKind::BoundaryPortal) {
            return buf.ports.count(ep.id) > 0 || touchingPortIds.count(ep.id) > 0;
        }
        return false;
    };

    for (const auto& [key, data] : graph.getAllCrossingWaypoints()) {
        if (data.waypoints.empty()) continue;
        if (buf.subgraphs.count(key.canvas_subgraph_id) > 0) {
            if (endpointValidInsideCopiedSubgraph(key.from) &&
                endpointValidInsideCopiedSubgraph(key.to)) {
                buf.crossingWaypoints.emplace_back(key, data);
            }
        } else if (endpointIsCopiedTopLevel(key.from) && endpointIsCopiedTopLevel(key.to)) {
            buf.crossingWaypoints.emplace_back(key, data);
        }
    }

    return buf;
}

void PasteCommand::execute(FactoryGraph& graph) {
    if (ed::GetCurrentEditor() != nullptr) {
        ed::ClearSelection();
    }
    if (!executed) {
        if (copy_buffer.isEmpty()) return;

        const uint64_t resolvedTargetSg =
            (targetSubgraphId == kRootSubgraphId || graph.getSubgraph(targetSubgraphId) != nullptr)
                ? targetSubgraphId
                : kRootSubgraphId;

        Vec2 anchor{0.0f, 0.0f};
        if (pasteAnchor.has_value()) {
            anchor = *pasteAnchor;
        } else if (ed::GetCurrentEditor() != nullptr && ImGui::GetCurrentContext() != nullptr) {
            const ImVec2 rawMouse = ImGui::GetMousePos();
            if (ImGui::IsMousePosValid(&rawMouse)) {
                const ImVec2 canvasPos = ed::ScreenToCanvas(rawMouse);
                if (std::isfinite(canvasPos.x) && std::isfinite(canvasPos.y)) {
                    anchor = Vec2{canvasPos.x, canvasPos.y};
                }
            }
        }

        // Determine top-level copied items (backward-compatible when rootCopied* sets are empty)
        std::unordered_set<uint64_t> topSubgraphs;
        if (!copy_buffer.rootCopiedSubgraphIds.empty()) {
            for (uint64_t sgId : copy_buffer.rootCopiedSubgraphIds) {
                if (copy_buffer.subgraphs.count(sgId) > 0) {
                    topSubgraphs.insert(sgId);
                }
            }
        } else {
            for (const auto& [sgId, sg] : copy_buffer.subgraphs) {
                if (copy_buffer.subgraphs.find(sg.parent_id) == copy_buffer.subgraphs.end()) {
                    topSubgraphs.insert(sgId);
                }
            }
        }

        std::unordered_set<uint64_t> topNodes;
        if (!copy_buffer.rootCopiedNodeIds.empty() || !copy_buffer.rootCopiedSubgraphIds.empty()) {
            for (uint64_t nid : copy_buffer.rootCopiedNodeIds) {
                if (copy_buffer.nodes.count(nid) > 0) {
                    topNodes.insert(nid);
                }
            }
        } else {
            for (const auto& [nid, node] : copy_buffer.nodes) {
                if (copy_buffer.subgraphs.find(node.subgraph_id) == copy_buffer.subgraphs.end()) {
                    topNodes.insert(nid);
                }
            }
        }

        // Compute centroid of ONLY top-level copied items (Subgraphs spec §6.4)
        Vec2 originalCenter{0.0f, 0.0f};
        size_t topCount = 0;
        for (uint64_t nid : topNodes) {
            const auto& node = copy_buffer.nodes.at(nid);
            const Vec2 pos = node.position.isFinite() ? node.position : Vec2{0.0f, 0.0f};
            originalCenter.x += pos.x;
            originalCenter.y += pos.y;
            ++topCount;
        }
        for (uint64_t sgId : topSubgraphs) {
            const auto& sg = copy_buffer.subgraphs.at(sgId);
            const Vec2 pos = sg.position.isFinite() ? sg.position : Vec2{0.0f, 0.0f};
            originalCenter.x += pos.x;
            originalCenter.y += pos.y;
            ++topCount;
        }

        Vec2 offset{0.0f, 0.0f};
        if (topCount > 0) {
            const float invCount = 1.0f / static_cast<float>(topCount);
            originalCenter.x *= invCount;
            originalCenter.y *= invCount;
            offset = Vec2{anchor.x - originalCenter.x, anchor.y - originalCenter.y};
        }

        // Topologically sort copied subgraphs (top-down: parents before children, deterministic by ID)
        std::vector<uint64_t> orderedOldSgIds;
        orderedOldSgIds.reserve(copy_buffer.subgraphs.size());
        {
            std::vector<uint64_t> allOldSgIds;
            allOldSgIds.reserve(copy_buffer.subgraphs.size());
            for (const auto& [sgId, _] : copy_buffer.subgraphs) {
                allOldSgIds.push_back(sgId);
            }
            std::sort(allOldSgIds.begin(), allOldSgIds.end());

            auto depthInBuffer = [&](uint64_t sgId) -> size_t {
                size_t d = 0;
                uint64_t cur = sgId;
                const size_t limit = copy_buffer.subgraphs.size() + 1;
                while (d < limit) {
                    auto it = copy_buffer.subgraphs.find(cur);
                    if (it == copy_buffer.subgraphs.end()) break;
                    if (topSubgraphs.count(cur) > 0 ||
                        copy_buffer.subgraphs.find(it->second.parent_id) == copy_buffer.subgraphs.end()) {
                        break;
                    }
                    cur = it->second.parent_id;
                    ++d;
                }
                return d;
            };

            std::sort(allOldSgIds.begin(), allOldSgIds.end(), [&](uint64_t a, uint64_t b) {
                const size_t da = depthInBuffer(a);
                const size_t db = depthInBuffer(b);
                if (da != db) return da < db;
                return a < b;
            });
            orderedOldSgIds = std::move(allOldSgIds);
        }

        std::unordered_map<uint64_t, uint64_t> oldToNewSubgraphMap;
        for (uint64_t oldSgId : orderedOldSgIds) {
            const Subgraph& oldSg = copy_buffer.subgraphs.at(oldSgId);
            const bool isTop = (topSubgraphs.count(oldSgId) > 0);
            uint64_t newParent = resolvedTargetSg;
            if (!isTop) {
                auto pIt = oldToNewSubgraphMap.find(oldSg.parent_id);
                if (pIt != oldToNewSubgraphMap.end()) {
                    newParent = pIt->second;
                }
            }
            const Vec2 oldPos = oldSg.position.isFinite() ? oldSg.position : Vec2{0.0f, 0.0f};
            const Vec2 newPos = isTop ? (oldPos + offset) : oldPos;

            const uint64_t newSgId = graph.addSubgraph(oldSg.name, newParent, newPos);
            if (newSgId == kRootSubgraphId) continue;

            if (oldSg.muted) {
                graph.setSubgraphMuted(newSgId, true);
            }
            if (oldSg.hide_unwired_pins) {
                graph.setSubgraphHideUnwiredPins(newSgId, true);
            }
            if (!oldSg.accent_color.empty()) {
                graph.setSubgraphAccentColor(newSgId, oldSg.accent_color);
            }
            if (oldSg.icon.kind != SubgraphIconKind::Auto) {
                graph.setSubgraphIcon(newSgId, oldSg.icon);
            }
            if (oldSg.camera.initialized) {
                graph.setSubgraphCamera(newSgId, oldSg.camera);
            }
            if (Subgraph* created = graph.getSubgraph(newSgId)) {
                created->size = oldSg.size;
            }
            oldToNewSubgraphMap[oldSgId] = newSgId;
            if (isTop) {
                pastedTopLevelSubgraphIds.push_back(newSgId);
                if (ed::GetCurrentEditor() != nullptr) {
                    ed::SelectNode(IdUtils::toSubgraphNodeId(newSgId), true);
                }
            }
        }

        // Create copied nodes in deterministic old-ID order
        std::vector<uint64_t> orderedOldNodeIds;
        orderedOldNodeIds.reserve(copy_buffer.nodes.size());
        for (const auto& [oldId, _] : copy_buffer.nodes) {
            orderedOldNodeIds.push_back(oldId);
        }
        std::sort(orderedOldNodeIds.begin(), orderedOldNodeIds.end());

        std::unordered_map<uint64_t, uint64_t> nodeIdMap;
        for (uint64_t oldId : orderedOldNodeIds) {
            const auto& node = copy_buffer.nodes.at(oldId);
            const bool isTop = (topNodes.count(oldId) > 0);
            uint64_t newNodeSg = resolvedTargetSg;
            if (!isTop) {
                auto sgIt = oldToNewSubgraphMap.find(node.subgraph_id);
                if (sgIt != oldToNewSubgraphMap.end()) {
                    newNodeSg = sgIt->second;
                }
            }
            const Vec2 oldPos = node.position.isFinite() ? node.position : Vec2{0.0f, 0.0f};
            const Vec2 newPos = isTop ? (oldPos + offset) : oldPos;

            uint64_t newId = static_cast<uint64_t>(-1);
            if (node.isVirtualTerminal()) {
                newId = graph.addVirtualNode(node.kind, node.virtual_resource_key, node.name);
            } else {
                newId = graph.addNode(node.name, node.selected_recipe_key);
            }

            auto newNodePtr = graph.getNode(newId);
            if (newNodePtr) {
                if (!node.isVirtualTerminal()) {
                    if (!node.machine_key.empty()) {
                        graph.changeMachine(newId, node.machine_key);
                    }
                    for (const auto& [paramId, paramVal] : node.params) {
                        if (node.param_exprs.find(paramId) == node.param_exprs.end()) {
                            graph.setNodeParam(newId, paramId, paramVal);
                        }
                    }
                    for (const auto& [paramId, paramExpr] : node.param_exprs) {
                        graph.setNodeParamExpr(newId, paramId, paramExpr);
                    }
                    if (!node.machine_constraint_expr.empty()) {
                        graph.setNodeMachineConstraintExpr(newId, node.machine_constraint_expr, node.machine_constraint_mode);
                    } else if (node.machine_constraint >= 0.0 && std::isfinite(node.machine_constraint)) {
                        graph.setNodeMachineConstraint(newId, node.machine_constraint, node.machine_constraint_mode);
                    } else if (node.machine_constraint_mode != ConstraintMode::AUTO) {
                        graph.setNodeMachineConstraintMode(newId, node.machine_constraint_mode);
                    }
                }
                if (newNodeSg != kRootSubgraphId) {
                    graph.setNodeSubgraph(newId, newNodeSg);
                }
                if (node.muted) {
                    graph.setNodeMuted(newId, true);
                }
                if (node.isVirtualTerminal() && node.local_only) {
                    graph.setNodeLocalOnly(newId, true);
                }
                graph.setNodePosition(newId, newPos);

                newNodePtr = graph.getNode(newId);
                pastedNodes.push_back(*newNodePtr);

                if (isTop) {
                    pastedTopLevelNodeIds.push_back(newId);
                    if (ed::GetCurrentEditor() != nullptr) {
                        ed::SelectNode(IdUtils::toNodeId(newId), true);
                    }
                }
                nodeIdMap[oldId] = newId;
            }
        }

        std::unordered_map<uint64_t, uint64_t> oldToNewPortMap;
        for (const auto& pair : nodeIdMap) {
            uint64_t oldNodeId = pair.first;
            uint64_t newNodeId = pair.second;

            const auto& oldNode = copy_buffer.nodes.at(oldNodeId);
            auto newNode = graph.getNode(newNodeId);

            if (newNode) {
                bool copiedPortFormulaError = false;
                auto mapPortList = [&](const std::vector<uint64_t>& oldList,
                                       const std::vector<uint64_t>& newList) {
                    for (size_t i = 0; i < oldList.size(); ++i) {
                        uint64_t oldPortId = oldList[i];
                        auto oldPortIt = copy_buffer.ports.find(oldPortId);
                        Port* matchedNewPort = nullptr;
                        if (oldPortIt != copy_buffer.ports.end() && !oldPortIt->second.slot_key.empty()) {
                            matchedNewPort = graph.getPortBySlot(newNodeId, oldPortIt->second.slot_key);
                        }
                        if (!matchedNewPort && i < newList.size()) {
                            matchedNewPort = graph.getPort(newList[i]);
                        }
                        if (matchedNewPort) {
                            oldToNewPortMap[oldPortId] = matchedNewPort->id;
                            if (oldPortIt != copy_buffer.ports.end()) {
                                matchedNewPort->constraint_expr = oldPortIt->second.constraint_expr;
                                matchedNewPort->constraint_expr_unit = oldPortIt->second.constraint_expr_unit;
                                matchedNewPort->constraint_expr_error = oldPortIt->second.constraint_expr_error;
                                matchedNewPort->user_constraint = oldPortIt->second.user_constraint;
                                matchedNewPort->constraint_mode = oldPortIt->second.constraint_mode;
                                if (!matchedNewPort->constraint_expr_error.empty()) {
                                    copiedPortFormulaError = true;
                                }
                            }
                        }
                    }
                };

                mapPortList(oldNode.input_ports, newNode->input_ports);
                mapPortList(oldNode.output_ports, newNode->output_ports);
                if (copiedPortFormulaError) {
                    graph.evaluateNode(newNodeId);
                    newNode = graph.getNode(newNodeId);
                }

                for (uint64_t newPortId : newNode->input_ports) {
                    if (Port* newPort = graph.getPort(newPortId)) {
                        pastedPorts.insert({newNodeId, *newPort});
                    }
                }
                for (uint64_t newPortId : newNode->output_ports) {
                    if (Port* newPort = graph.getPort(newPortId)) {
                        pastedPorts.insert({newNodeId, *newPort});
                    }
                }
            }
        }

        // Remap portal_positions on copied subgraphs and snapshot pastedSubgraphs
        for (uint64_t oldSgId : orderedOldSgIds) {
            auto mapIt = oldToNewSubgraphMap.find(oldSgId);
            if (mapIt == oldToNewSubgraphMap.end()) continue;
            const uint64_t newSgId = mapIt->second;
            const Subgraph& oldSg = copy_buffer.subgraphs.at(oldSgId);
            for (const auto& [oldPeerPortId, pos] : oldSg.portal_positions) {
                auto pIt = oldToNewPortMap.find(oldPeerPortId);
                if (pIt != oldToNewPortMap.end()) {
                    graph.setSubgraphPortalPosition(newSgId, pIt->second, pos);
                } else if (mapExternalConnections && graph.getPort(oldPeerPortId) != nullptr) {
                    graph.setSubgraphPortalPosition(newSgId, oldPeerPortId, pos);
                }
            }
            if (const Subgraph* finalSg = graph.getSubgraph(newSgId)) {
                pastedSubgraphs.push_back(*finalSg);
            }
        }

        for (const auto& conn : copy_buffer.connections) {
            uint64_t fromPort = conn.from_port;
            uint64_t toPort = conn.to_port;

            bool fromIsCopied = oldToNewPortMap.find(fromPort) != oldToNewPortMap.end();
            bool toIsCopied = oldToNewPortMap.find(toPort) != oldToNewPortMap.end();

            if (fromIsCopied && toIsCopied) {
                uint64_t newFromPort = oldToNewPortMap[fromPort];
                uint64_t newToPort = oldToNewPortMap[toPort];
                uint64_t newConnId = graph.addConnection(newFromPort, newToPort);
                if (newConnId != static_cast<uint64_t>(-1)) {
                    if (!conn.waypoints.empty()) {
                        // Translate waypoints only when both endpoints are top-level copied nodes;
                        // inner same-subgraph wires keep exact relative coordinates inside their copied subgraph.
                        const auto fpIt = copy_buffer.ports.find(fromPort);
                        const auto tpIt = copy_buffer.ports.find(toPort);
                        const bool bothTopLevel =
                            fpIt != copy_buffer.ports.end() && tpIt != copy_buffer.ports.end() &&
                            topNodes.count(fpIt->second.node_id) > 0 &&
                            topNodes.count(tpIt->second.node_id) > 0;
                        const Vec2 wpDelta = bothTopLevel ? offset : Vec2{0.0f, 0.0f};

                        std::vector<Vec2> translated;
                        translated.reserve(conn.waypoints.size());
                        std::optional<size_t> translatedLabelIdx;
                        for (size_t i = 0; i < conn.waypoints.size(); ++i) {
                            const Vec2& wp = conn.waypoints[i];
                            if (wp.isFinite()) {
                                if (conn.label_waypoint_index.has_value() &&
                                    *conn.label_waypoint_index == i) {
                                    translatedLabelIdx = translated.size();
                                }
                                translated.push_back(Vec2{wp.x + wpDelta.x, wp.y + wpDelta.y});
                            }
                        }
                        if (!translated.empty()) {
                            graph.setConnectionWaypoints(newConnId, std::move(translated));
                            if (translatedLabelIdx.has_value()) {
                                graph.setConnectionLabelWaypoint(newConnId, translatedLabelIdx);
                            }
                        }
                    }
                    if (auto conn_ptr = graph.getConnection(newConnId)) {
                        pastedConnections.push_back(*conn_ptr);
                    }
                }
            }

            if (mapExternalConnections) {
                if (fromIsCopied && !toIsCopied) {
                    uint64_t newFromPort = oldToNewPortMap[fromPort];
                    uint64_t originalToPort = toPort;
                    uint64_t newConnId = graph.addConnection(newFromPort, originalToPort);
                    if (newConnId != static_cast<uint64_t>(-1)) {
                        if (auto conn_ptr = graph.getConnection(newConnId)) {
                            pastedConnections.push_back(*conn_ptr);
                        }
                    }
                } else if (!fromIsCopied && toIsCopied) {
                    uint64_t originalFromPort = fromPort;
                    uint64_t newToPort = oldToNewPortMap[toPort];
                    uint64_t newConnId = graph.addConnection(originalFromPort, newToPort);
                    if (newConnId != static_cast<uint64_t>(-1)) {
                        if (auto conn_ptr = graph.getConnection(newConnId)) {
                            pastedConnections.push_back(*conn_ptr);
                        }
                    }
                }
            }
        }

        // Remap internal / top-level crossing waypoints
        auto remapEndpoint = [&](const VisualEndpointKey& ep) -> std::optional<VisualEndpointKey> {
            VisualEndpointKey out = ep;
            switch (ep.kind) {
                case VisualEndpointKind::RealPort: {
                    auto it = oldToNewPortMap.find(ep.id);
                    if (it != oldToNewPortMap.end()) {
                        out.id = it->second;
                        return out;
                    }
                    return std::nullopt;
                }
                case VisualEndpointKind::SubgraphProxyPin: {
                    auto it = oldToNewSubgraphMap.find(ep.id);
                    if (it != oldToNewSubgraphMap.end()) {
                        out.id = it->second;
                        return out;
                    }
                    return std::nullopt;
                }
                case VisualEndpointKind::BoundaryPortal: {
                    auto it = oldToNewPortMap.find(ep.id);
                    if (it != oldToNewPortMap.end()) {
                        out.id = it->second;
                        return out;
                    }
                    if (mapExternalConnections && graph.getPort(ep.id) != nullptr) {
                        return out;
                    }
                    return std::nullopt;
                }
            }
            return std::nullopt;
        };

        for (const auto& [oldKey, oldData] : copy_buffer.crossingWaypoints) {
            if (oldData.waypoints.empty()) continue;
            uint64_t newCanvas = resolvedTargetSg;
            bool translateByOffset = true;
            auto cIt = oldToNewSubgraphMap.find(oldKey.canvas_subgraph_id);
            if (cIt != oldToNewSubgraphMap.end()) {
                newCanvas = cIt->second;
                translateByOffset = false;
            }
            const auto newFrom = remapEndpoint(oldKey.from);
            const auto newTo = remapEndpoint(oldKey.to);
            if (!newFrom.has_value() || !newTo.has_value()) continue;

            CrossingWaypointData newData = oldData;
            if (translateByOffset) {
                for (Vec2& wp : newData.waypoints) {
                    if (wp.isFinite()) {
                        wp = wp + offset;
                    }
                }
            }
            CrossingWaypointKey newKey{newCanvas, *newFrom, *newTo};
            graph.setCrossingWaypoints(newKey, newData);
            pastedCrossingWaypoints.emplace_back(std::move(newKey), std::move(newData));
        }

        graph.updateWireStates();
        executed = true;
    } else {
        for (const auto& sg : pastedSubgraphs) {
            graph.restoreSubgraph(sg);
        }
        for (const auto& node : pastedNodes) {
            std::vector<Port> ports;
            auto range = pastedPorts.equal_range(node.id);
            for (auto it = range.first; it != range.second; ++it) {
                ports.push_back(it->second);
            }
            graph.restoreNode(node, ports);
        }
        for (const auto& conn : pastedConnections) {
            graph.restoreConnection(conn);
        }
        for (const auto& [key, data] : pastedCrossingWaypoints) {
            graph.setCrossingWaypoints(key, data);
        }
        if (ed::GetCurrentEditor() != nullptr) {
            for (uint64_t nid : pastedTopLevelNodeIds) {
                ed::SelectNode(IdUtils::toNodeId(nid), true);
            }
            for (uint64_t sgId : pastedTopLevelSubgraphIds) {
                ed::SelectNode(IdUtils::toSubgraphNodeId(sgId), true);
            }
        }
        graph.updateWireStates();
    }
}

void PasteCommand::undo(FactoryGraph& graph) {
    for (const auto& [key, _] : pastedCrossingWaypoints) {
        graph.clearCrossingWaypoints(key);
    }
    for (const auto& node : pastedNodes) {
        graph.removeNode(node.id);
    }
    for (auto it = pastedSubgraphs.rbegin(); it != pastedSubgraphs.rend(); ++it) {
        graph.removeSubgraph(it->id);
    }
}

namespace {

void snapshotNodeState(FactoryGraph& graph, uint64_t nodeId,
                       Node& outNode,
                       std::vector<Port>& outPorts,
                       std::vector<Connection>& outConnections) {
    Node* node = graph.getNode(nodeId);
    if (!node) return;
    outNode = *node;
    outPorts.clear();
    outConnections.clear();

    std::unordered_set<uint64_t> recordedConns;
    auto collectPort = [&](uint64_t pid) {
        if (Port* p = graph.getPort(pid)) {
            outPorts.push_back(*p);
        }
        for (Connection* c : graph.getConnectionsForPort(pid)) {
            if (c && recordedConns.insert(c->id).second) {
                outConnections.push_back(*c);
            }
        }
    };

    for (uint64_t pid : outNode.input_ports) collectPort(pid);
    for (uint64_t pid : outNode.output_ports) collectPort(pid);
}

void restoreNodeSnapshot(FactoryGraph& graph, uint64_t nodeId,
                         const Node& beforeNode,
                         const std::vector<Port>& beforePorts,
                         const std::vector<Connection>& beforeConnections) {
    Node* node = graph.getNode(nodeId);
    if (!node) return;

    std::unordered_set<uint64_t> beforePortIds;
    for (const auto& bp : beforePorts) {
        beforePortIds.insert(bp.id);
    }

    std::vector<uint64_t> currentPorts;
    currentPorts.insert(currentPorts.end(), node->input_ports.begin(), node->input_ports.end());
    currentPorts.insert(currentPorts.end(), node->output_ports.begin(), node->output_ports.end());

    for (uint64_t pid : currentPorts) {
        if (beforePortIds.find(pid) == beforePortIds.end()) {
            graph.removePort(pid);
        }
    }

    node = graph.getNode(nodeId);
    if (!node) return;

    node->name = beforeNode.name;
    node->machine_key = beforeNode.machine_key;
    node->selected_recipe_key = beforeNode.selected_recipe_key;
    node->params = beforeNode.params;
    node->param_exprs = beforeNode.param_exprs;
    node->param_expr_errors = beforeNode.param_expr_errors;
    node->unresolved_params = beforeNode.unresolved_params;
    node->invalid_param_raw = beforeNode.invalid_param_raw;
    node->machine_constraint_expr = beforeNode.machine_constraint_expr;
    node->machine_constraint = beforeNode.machine_constraint;
    node->machine_constraint_error = beforeNode.machine_constraint_error;
    node->machine_constraint_mode = beforeNode.machine_constraint_mode;
    node->muted = beforeNode.muted;
    node->is_unresolved = beforeNode.is_unresolved;
    node->unresolved_json = beforeNode.unresolved_json;
    node->input_ports = beforeNode.input_ports;
    node->output_ports = beforeNode.output_ports;

    for (const auto& bp : beforePorts) {
        if (Port* existing = graph.getPort(bp.id)) {
            *existing = bp;
        } else {
            graph.addPort(bp.resource_key, bp.node_id, bp.slot_key, bp.id);
            if (Port* restored = graph.getPort(bp.id)) {
                *restored = bp;
            }
        }
    }

    graph.evaluateNode(nodeId);

    for (const auto& bc : beforeConnections) {
        if (!graph.getConnection(bc.id)) {
            graph.restoreConnection(bc);
        }
    }
}

} // namespace

void ChangeMachineCommand::execute(FactoryGraph& graph) {
    if (!m_executed) {
        Node* node = graph.getNode(nodeId);
        if (!node) return;

        snapshotNodeState(graph, nodeId, m_beforeNode, m_beforePorts, m_beforeConnections);

        std::unordered_set<uint64_t> beforePortIds;
        for (const auto& bp : m_beforePorts) beforePortIds.insert(bp.id);

        if (!graph.changeMachine(nodeId, newMachine)) {
            return;
        }

        node = graph.getNode(nodeId);
        if (node) {
            auto recordNewPorts = [&](const std::vector<uint64_t>& portIds) {
                for (uint64_t pid : portIds) {
                    if (beforePortIds.find(pid) == beforePortIds.end()) {
                        if (const Port* p = graph.getPort(pid)) {
                            if (!p->slot_key.empty()) {
                                m_addedPortIds[p->slot_key] = p->id;
                            }
                        }
                    }
                }
            };
            recordNewPorts(node->input_ports);
            recordNewPorts(node->output_ports);
        }

        m_executed = true;
    } else {
        graph.changeMachine(nodeId, newMachine, m_addedPortIds);
    }
}

void ChangeMachineCommand::undo(FactoryGraph& graph) {
    if (!m_executed) return;
    restoreNodeSnapshot(graph, nodeId, m_beforeNode, m_beforePorts, m_beforeConnections);
}

void ChangeRecipeCommand::execute(FactoryGraph& graph) {
    if (!m_executed) {
        Node* node = graph.getNode(nodeId);
        if (!node) return;

        snapshotNodeState(graph, nodeId, m_beforeNode, m_beforePorts, m_beforeConnections);

        std::unordered_set<uint64_t> beforePortIds;
        for (const auto& bp : m_beforePorts) {
            beforePortIds.insert(bp.id);
        }

        // Snapshot all crossing waypoints so any routing pruned by dropped connections is fully restorable on undo.
        m_beforeCrossingWaypoints.clear();
        for (const auto& [key, data] : graph.getAllCrossingWaypoints()) {
            m_beforeCrossingWaypoints.emplace_back(key, data);
        }

        m_lastResult = graph.replaceNodeRecipe(nodeId, newRecipe, {}, preferredMachine);
        if (!m_lastResult.ok) {
            return;
        }

        node = graph.getNode(nodeId);
        if (node) {
            auto recordNewPorts = [&](const std::vector<uint64_t>& portIds) {
                for (uint64_t pid : portIds) {
                    if (beforePortIds.find(pid) == beforePortIds.end()) {
                        if (const Port* p = graph.getPort(pid)) {
                            if (!p->slot_key.empty()) {
                                m_addedPortIds[p->slot_key] = p->id;
                            }
                        }
                    }
                }
            };
            recordNewPorts(node->input_ports);
            recordNewPorts(node->output_ports);
        }

        m_executed = true;
    } else {
        m_lastResult = graph.replaceNodeRecipe(nodeId, newRecipe, m_addedPortIds, preferredMachine);
    }
}

void ChangeRecipeCommand::undo(FactoryGraph& graph) {
    if (!m_executed) return;
    restoreNodeSnapshot(graph, nodeId, m_beforeNode, m_beforePorts, m_beforeConnections);
    for (const auto& [key, data] : m_beforeCrossingWaypoints) {
        graph.setCrossingWaypoints(key, data);
    }
}

void SetGlobalParamCommand::execute(FactoryGraph& graph) {
    if (isFormulaEdit) {
        if (newFormula.has_value()) {
            graph.setGlobalParamExpr(paramId, newFormula);
        } else {
            graph.clearGlobalParam(paramId);
        }
        return;
    }
    if (newValue.has_value()) {
        graph.setGlobalParam(paramId, *newValue);
    } else {
        graph.clearGlobalParam(paramId);
    }
}

void SetGlobalParamCommand::undo(FactoryGraph& graph) {
    if (isFormulaEdit) {
        if (oldFormula.has_value()) {
            graph.setGlobalParamExpr(paramId, oldFormula);
        } else {
            graph.clearGlobalParam(paramId);
        }
        return;
    }
    if (oldValue.has_value()) {
        graph.setGlobalParam(paramId, *oldValue);
    } else {
        graph.clearGlobalParam(paramId);
    }
}

void SetRateUnitCommand::execute(FactoryGraph& graph) {
    graph.setRateUnit(newUnit);
}

void SetRateUnitCommand::undo(FactoryGraph& graph) {
    graph.setRateUnit(oldUnit);
}

void SetDisplayPrecisionCommand::execute(FactoryGraph& graph) {
    graph.setDisplayPrecision(newPrecision);
}

void SetDisplayPrecisionCommand::undo(FactoryGraph& graph) {
    graph.setDisplayPrecision(oldPrecision);
}

// ============================================================================
// Subgraph Commands Implementation (Subgraphs Spec §6.2, §6.3)
// ============================================================================

namespace {

constexpr Vec2 kDefaultSubgraphCardSize{160.0f, 80.0f};
constexpr Vec2 kDefaultNodeBoundsSize{140.0f, 70.0f};
constexpr float kMoveMembershipGapX = 60.0f;

Vec2 effectiveNodeSize(const Node& n) {
    return (n.size.isFinite() && n.size.x > 0.0f && n.size.y > 0.0f)
        ? n.size
        : kDefaultNodeBoundsSize;
}

Vec2 effectiveSubgraphSize(const Subgraph& sg) {
    return (sg.size.isFinite() && sg.size.x > 0.0f && sg.size.y > 0.0f)
        ? sg.size
        : kDefaultSubgraphCardSize;
}

struct AabbAccum {
    bool valid = false;
    Vec2 min{std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity()};
    Vec2 max{-std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity()};

    void addBox(const Vec2& pos, const Vec2& size) {
        const Vec2 p = pos.isFinite() ? pos : Vec2{0.0f, 0.0f};
        const Vec2 s = (size.isFinite() && size.x >= 0.0f && size.y >= 0.0f) ? size : Vec2{0.0f, 0.0f};
        min.x = std::min(min.x, p.x);
        min.y = std::min(min.y, p.y);
        max.x = std::max(max.x, p.x + s.x);
        max.y = std::max(max.y, p.y + s.y);
        valid = true;
    }

    Vec2 center() const {
        if (!valid) return Vec2{0.0f, 0.0f};
        return Vec2{(min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f};
    }
};

std::vector<Vec2> translateWaypoints(const std::vector<Vec2>& wps, const Vec2& delta) {
    std::vector<Vec2> out;
    out.reserve(wps.size());
    for (const Vec2& wp : wps) {
        out.push_back(wp.isFinite() ? (wp + delta) : wp);
    }
    return out;
}

CrossingWaypointData translateCrossingData(const CrossingWaypointData& data, const Vec2& delta) {
    CrossingWaypointData out = data;
    out.waypoints = translateWaypoints(data.waypoints, delta);
    return out;
}

} // namespace

void CreateSubgraphCommand::execute(FactoryGraph& graph) {
    if (!m_executed) {
        const uint64_t id = graph.addSubgraph(m_name, m_parentId, m_position);
        if (id == kRootSubgraphId) return;
        if (const Subgraph* sg = graph.getSubgraph(id)) {
            m_createdSubgraph = *sg;
        }
        m_executed = true;
    } else {
        graph.restoreSubgraph(m_createdSubgraph);
    }
}

void CreateSubgraphCommand::undo(FactoryGraph& graph) {
    if (!m_executed) return;
    graph.removeSubgraph(m_createdSubgraph.id);
}

void GroupSubgraphCommand::execute(FactoryGraph& graph) {
    if (!m_executed) {
        if (m_parentId != kRootSubgraphId && graph.getSubgraph(m_parentId) == nullptr) {
            return;
        }

        // Filter and deduplicate direct children of m_parentId
        std::vector<uint64_t> validNodes;
        std::unordered_set<uint64_t> movedNodeSet;
        for (uint64_t nid : m_inputNodeIds) {
            const Node* n = graph.getNode(nid);
            if (n && n->subgraph_id == m_parentId && movedNodeSet.insert(nid).second) {
                validNodes.push_back(nid);
            }
        }
        std::sort(validNodes.begin(), validNodes.end());

        std::vector<uint64_t> validSubgraphs;
        std::unordered_set<uint64_t> movedSubgraphSet;
        for (uint64_t sgId : m_inputSubgraphIds) {
            const Subgraph* sg = graph.getSubgraph(sgId);
            if (sg && sg->parent_id == m_parentId && movedSubgraphSet.insert(sgId).second) {
                validSubgraphs.push_back(sgId);
            }
        }
        std::sort(validSubgraphs.begin(), validSubgraphs.end());

        if (validNodes.empty() && validSubgraphs.empty()) {
            return;
        }

        // Bounding box center C of selected direct items in m_parentId
        AabbAccum bounds;
        for (uint64_t nid : validNodes) {
            const Node* n = graph.getNode(nid);
            bounds.addBox(n->position, effectiveNodeSize(*n));
        }
        for (uint64_t sgId : validSubgraphs) {
            const Subgraph* sg = graph.getSubgraph(sgId);
            bounds.addBox(sg->position, effectiveSubgraphSize(*sg));
        }
        const Vec2 center = bounds.center();
        const Vec2 negCenter{-center.x, -center.y};

        const std::string finalName = !m_requestedName.empty()
            ? m_requestedName
            : proposeSubgraphName(graph, m_parentId, validNodes, validSubgraphs);

        const uint64_t newSgId = graph.addSubgraph(finalName, m_parentId, center);
        if (newSgId == kRootSubgraphId) return;

        // Collect all nodes that will live in newSgId's subtree (for crossing-boundary detection)
        std::unordered_set<uint64_t> groupedSubtreeNodes = movedNodeSet;
        for (uint64_t sgId : validSubgraphs) {
            for (uint64_t nid : graph.collectSubgraphDescendantNodes(sgId)) {
                groupedSubtreeNodes.insert(nid);
            }
        }

        // Snapshot & move direct nodes and direct child subgraphs
        m_movedNodes.reserve(validNodes.size());
        for (uint64_t nid : validNodes) {
            const Node* n = graph.getNode(nid);
            const Vec2 oldPos = n->position.isFinite() ? n->position : Vec2{0.0f, 0.0f};
            const Vec2 newPos = oldPos + negCenter;
            m_movedNodes.push_back(MovedItem{nid, oldPos, newPos});
            graph.setNodeSubgraph(nid, newSgId);
            graph.setNodePosition(nid, newPos);
        }

        m_movedSubgraphs.reserve(validSubgraphs.size());
        for (uint64_t sgId : validSubgraphs) {
            const Subgraph* sg = graph.getSubgraph(sgId);
            const Vec2 oldPos = sg->position.isFinite() ? sg->position : Vec2{0.0f, 0.0f};
            const Vec2 newPos = oldPos + negCenter;
            m_movedSubgraphs.push_back(MovedItem{sgId, oldPos, newPos});
            graph.setSubgraphParent(sgId, newSgId);
            graph.setSubgraphPosition(sgId, newPos);
        }

        // Update Connection::waypoints (translate internal same-subgraph wires; clear newly crossing wires)
        for (const Connection& conn : graph.getConnections()) {
            if (conn.waypoints.empty()) continue;
            const Port* fp = graph.getPort(conn.from_port);
            const Port* tp = graph.getPort(conn.to_port);
            if (!fp || !tp) continue;

            const bool fromMovedDirect = movedNodeSet.count(fp->node_id) > 0;
            const bool toMovedDirect = movedNodeSet.count(tp->node_id) > 0;

            if (fromMovedDirect && toMovedDirect) {
                ConnWaypointChange chg;
                chg.connId = conn.id;
                chg.oldWaypoints = conn.waypoints;
                chg.oldLabelIdx = conn.label_waypoint_index;
                chg.newWaypoints = translateWaypoints(conn.waypoints, negCenter);
                chg.newLabelIdx = conn.label_waypoint_index;
                graph.setConnectionWaypoints(conn.id, chg.newWaypoints);
                graph.setConnectionLabelWaypoint(conn.id, chg.newLabelIdx);
                m_connWaypointChanges.push_back(std::move(chg));
            } else {
                const bool fromInGrouped = groupedSubtreeNodes.count(fp->node_id) > 0;
                const bool toInGrouped = groupedSubtreeNodes.count(tp->node_id) > 0;
                if (fromInGrouped != toInGrouped) {
                    const Node* fn = graph.getNode(fp->node_id);
                    const Node* tn = graph.getNode(tp->node_id);
                    const bool otherOnParent =
                        (fromInGrouped && tn && tn->subgraph_id == m_parentId) ||
                        (toInGrouped && fn && fn->subgraph_id == m_parentId);
                    if (otherOnParent) {
                        ConnWaypointChange chg;
                        chg.connId = conn.id;
                        chg.oldWaypoints = conn.waypoints;
                        chg.oldLabelIdx = conn.label_waypoint_index;
                        graph.clearConnectionWaypoints(conn.id);
                        m_connWaypointChanges.push_back(std::move(chg));
                    }
                }
            }
        }

        // Migrate / clear CrossingWaypointData on m_parentId
        auto endpointMovedDirect = [&](const VisualEndpointKey& ep) -> bool {
            if (ep.kind == VisualEndpointKind::RealPort) {
                const Port* p = graph.getPort(ep.id);
                return p != nullptr && movedNodeSet.count(p->node_id) > 0;
            }
            if (ep.kind == VisualEndpointKind::SubgraphProxyPin) {
                return movedSubgraphSet.count(ep.id) > 0;
            }
            return false;
        };

        std::vector<std::pair<CrossingWaypointKey, CrossingWaypointData>> parentEntries;
        for (const auto& [key, data] : graph.getAllCrossingWaypoints()) {
            if (key.canvas_subgraph_id == m_parentId) {
                parentEntries.emplace_back(key, data);
            }
        }
        for (const auto& [key, data] : parentEntries) {
            const bool fromMoved = endpointMovedDirect(key.from);
            const bool toMoved = endpointMovedDirect(key.to);
            if (!fromMoved && !toMoved) continue;

            m_removedCrossingWaypoints.emplace_back(key, data);
            graph.clearCrossingWaypoints(key);

            if (fromMoved && toMoved) {
                CrossingWaypointKey migratedKey{newSgId, key.from, key.to};
                CrossingWaypointData migratedData = translateCrossingData(data, negCenter);
                graph.setCrossingWaypoints(migratedKey, migratedData);
                m_migratedCrossingWaypoints.emplace_back(std::move(migratedKey), std::move(migratedData));
            }
        }

        // Compute deterministic card size & center card at C - cardSize * 0.5 (unless overridden)
        Vec2 cardSize = kDefaultSubgraphCardSize;
        const SubgraphCanvasView parentView = buildSubgraphCanvasView(graph, nullptr, m_parentId);
        for (const auto& cardView : parentView.subgraph_cards) {
            if (cardView.subgraph_id == newSgId) {
                cardSize = computeSubgraphCardLayout(cardView, NodeDensity::Default).size;
                break;
            }
        }
        const Vec2 finalCardPos = m_cardPositionOverride.has_value()
            ? *m_cardPositionOverride
            : Vec2{center.x - cardSize.x * 0.5f, center.y - cardSize.y * 0.5f};

        graph.setSubgraphPosition(newSgId, finalCardPos);
        if (Subgraph* created = graph.getSubgraph(newSgId)) {
            created->size = cardSize;
            m_createdSubgraph = *created;
        }
        m_executed = true;
    } else {
        graph.restoreSubgraph(m_createdSubgraph);
        for (const auto& mn : m_movedNodes) {
            graph.setNodeSubgraph(mn.id, m_createdSubgraph.id);
            graph.setNodePosition(mn.id, mn.newPos);
        }
        for (const auto& ms : m_movedSubgraphs) {
            graph.setSubgraphParent(ms.id, m_createdSubgraph.id);
            graph.setSubgraphPosition(ms.id, ms.newPos);
        }
        for (const auto& chg : m_connWaypointChanges) {
            if (chg.newWaypoints.empty()) {
                graph.clearConnectionWaypoints(chg.connId);
            } else {
                graph.setConnectionWaypoints(chg.connId, chg.newWaypoints);
                graph.setConnectionLabelWaypoint(chg.connId, chg.newLabelIdx);
            }
        }
        for (const auto& [key, _] : m_removedCrossingWaypoints) {
            graph.clearCrossingWaypoints(key);
        }
        for (const auto& [key, data] : m_migratedCrossingWaypoints) {
            graph.setCrossingWaypoints(key, data);
        }
    }
}

void GroupSubgraphCommand::undo(FactoryGraph& graph) {
    if (!m_executed) return;
    for (const auto& [key, _] : m_migratedCrossingWaypoints) {
        graph.clearCrossingWaypoints(key);
    }
    for (const auto& mn : m_movedNodes) {
        graph.setNodeSubgraph(mn.id, m_parentId);
        graph.setNodePosition(mn.id, mn.oldPos);
    }
    for (const auto& ms : m_movedSubgraphs) {
        graph.setSubgraphParent(ms.id, m_parentId);
        graph.setSubgraphPosition(ms.id, ms.oldPos);
    }
    for (const auto& chg : m_connWaypointChanges) {
        graph.setConnectionWaypoints(chg.connId, chg.oldWaypoints);
        graph.setConnectionLabelWaypoint(chg.connId, chg.oldLabelIdx);
    }
    for (const auto& [key, data] : m_removedCrossingWaypoints) {
        graph.setCrossingWaypoints(key, data);
    }
    graph.removeSubgraph(m_createdSubgraph.id);
}

void UngroupSubgraphCommand::execute(FactoryGraph& graph) {
    if (!m_executed) {
        const Subgraph* sg = graph.getSubgraph(m_subgraphId);
        if (!sg) return;
        m_removedSubgraph = *sg;
        const uint64_t parentId = m_removedSubgraph.parent_id;
        const bool bakeMuted = m_removedSubgraph.muted;

        m_ungroupedNodeIds = graph.getDirectChildNodes(m_subgraphId);
        m_ungroupedSubgraphIds = graph.getDirectChildSubgraphs(m_subgraphId);
        std::unordered_set<uint64_t> directNodeSet(m_ungroupedNodeIds.begin(), m_ungroupedNodeIds.end());

        AabbAccum innerBounds;
        for (uint64_t nid : m_ungroupedNodeIds) {
            if (const Node* n = graph.getNode(nid)) {
                innerBounds.addBox(n->position, effectiveNodeSize(*n));
            }
        }
        for (uint64_t cid : m_ungroupedSubgraphIds) {
            if (const Subgraph* c = graph.getSubgraph(cid)) {
                innerBounds.addBox(c->position, effectiveSubgraphSize(*c));
            }
        }
        const Vec2 innerCenter = innerBounds.center();
        const Vec2 sgSize = effectiveSubgraphSize(m_removedSubgraph);
        const Vec2 targetCenter = m_removedSubgraph.position + sgSize * 0.5f;
        const Vec2 delta = targetCenter - innerCenter;

        // Move direct child nodes and bake mute if S.muted == true (S9, INV-SOLVE-2)
        m_childNodes.reserve(m_ungroupedNodeIds.size());
        for (uint64_t nid : m_ungroupedNodeIds) {
            const Node* n = graph.getNode(nid);
            if (!n) continue;
            ChildState st;
            st.id = nid;
            st.oldPos = n->position.isFinite() ? n->position : Vec2{0.0f, 0.0f};
            st.newPos = st.oldPos + delta;
            st.oldMuted = n->muted;
            st.newMuted = bakeMuted ? true : n->muted;
            m_childNodes.push_back(st);

            graph.setNodeSubgraph(nid, parentId);
            graph.setNodePosition(nid, st.newPos);
            if (st.newMuted != st.oldMuted) {
                graph.setNodeMuted(nid, st.newMuted);
            }
        }

        // Move direct child subgraphs and bake mute if S.muted == true
        m_childSubgraphs.reserve(m_ungroupedSubgraphIds.size());
        for (uint64_t cid : m_ungroupedSubgraphIds) {
            const Subgraph* c = graph.getSubgraph(cid);
            if (!c) continue;
            ChildState st;
            st.id = cid;
            st.oldPos = c->position.isFinite() ? c->position : Vec2{0.0f, 0.0f};
            st.newPos = st.oldPos + delta;
            st.oldMuted = c->muted;
            st.newMuted = bakeMuted ? true : c->muted;
            m_childSubgraphs.push_back(st);

            graph.setSubgraphParent(cid, parentId);
            graph.setSubgraphPosition(cid, st.newPos);
            if (st.newMuted != st.oldMuted) {
                graph.setSubgraphMuted(cid, st.newMuted);
            }
        }

        // Translate Connection::waypoints for connections between direct child nodes of S
        for (const Connection& conn : graph.getConnections()) {
            if (conn.waypoints.empty()) continue;
            const Port* fp = graph.getPort(conn.from_port);
            const Port* tp = graph.getPort(conn.to_port);
            if (!fp || !tp) continue;
            if (directNodeSet.count(fp->node_id) > 0 && directNodeSet.count(tp->node_id) > 0) {
                ConnWaypointChange chg;
                chg.connId = conn.id;
                chg.oldWaypoints = conn.waypoints;
                chg.oldLabelIdx = conn.label_waypoint_index;
                chg.newWaypoints = translateWaypoints(conn.waypoints, delta);
                chg.newLabelIdx = conn.label_waypoint_index;
                graph.setConnectionWaypoints(conn.id, chg.newWaypoints);
                graph.setConnectionLabelWaypoint(conn.id, chg.newLabelIdx);
                m_connWaypointChanges.push_back(std::move(chg));
            }
        }

        // Migrate internal crossing waypoints from S -> parent, and clear S-referenced crossing waypoints
        std::vector<std::pair<CrossingWaypointKey, CrossingWaypointData>> affectedCrossing;
        for (const auto& [key, data] : graph.getAllCrossingWaypoints()) {
            const bool onS = (key.canvas_subgraph_id == m_subgraphId);
            const bool refsSOnParent =
                (key.canvas_subgraph_id == parentId) &&
                ((key.from.kind == VisualEndpointKind::SubgraphProxyPin && key.from.id == m_subgraphId) ||
                 (key.to.kind == VisualEndpointKind::SubgraphProxyPin && key.to.id == m_subgraphId));
            if (onS || refsSOnParent) {
                affectedCrossing.emplace_back(key, data);
            }
        }

        for (const auto& [key, data] : affectedCrossing) {
            m_removedCrossingWaypoints.emplace_back(key, data);
            graph.clearCrossingWaypoints(key);

            if (key.canvas_subgraph_id == m_subgraphId &&
                key.from.kind != VisualEndpointKind::BoundaryPortal &&
                key.to.kind != VisualEndpointKind::BoundaryPortal) {
                CrossingWaypointKey migratedKey{parentId, key.from, key.to};
                CrossingWaypointData migratedData = translateCrossingData(data, delta);
                graph.setCrossingWaypoints(migratedKey, migratedData);
                m_migratedCrossingWaypoints.emplace_back(std::move(migratedKey), std::move(migratedData));
            }
        }

        graph.removeSubgraph(m_subgraphId);
        m_executed = true;
    } else {
        const uint64_t parentId = m_removedSubgraph.parent_id;
        for (const auto& cn : m_childNodes) {
            graph.setNodeSubgraph(cn.id, parentId);
            graph.setNodePosition(cn.id, cn.newPos);
            graph.setNodeMuted(cn.id, cn.newMuted);
        }
        for (const auto& cs : m_childSubgraphs) {
            graph.setSubgraphParent(cs.id, parentId);
            graph.setSubgraphPosition(cs.id, cs.newPos);
            graph.setSubgraphMuted(cs.id, cs.newMuted);
        }
        for (const auto& chg : m_connWaypointChanges) {
            graph.setConnectionWaypoints(chg.connId, chg.newWaypoints);
            graph.setConnectionLabelWaypoint(chg.connId, chg.newLabelIdx);
        }
        for (const auto& [key, _] : m_removedCrossingWaypoints) {
            graph.clearCrossingWaypoints(key);
        }
        for (const auto& [key, data] : m_migratedCrossingWaypoints) {
            graph.setCrossingWaypoints(key, data);
        }
        graph.removeSubgraph(m_subgraphId);
    }
}

void UngroupSubgraphCommand::undo(FactoryGraph& graph) {
    if (!m_executed) return;
    graph.restoreSubgraph(m_removedSubgraph);
    for (const auto& [key, _] : m_migratedCrossingWaypoints) {
        graph.clearCrossingWaypoints(key);
    }
    for (const auto& cn : m_childNodes) {
        graph.setNodeSubgraph(cn.id, m_subgraphId);
        graph.setNodePosition(cn.id, cn.oldPos);
        graph.setNodeMuted(cn.id, cn.oldMuted);
    }
    for (const auto& cs : m_childSubgraphs) {
        graph.setSubgraphParent(cs.id, m_subgraphId);
        graph.setSubgraphPosition(cs.id, cs.oldPos);
        graph.setSubgraphMuted(cs.id, cs.oldMuted);
    }
    for (const auto& chg : m_connWaypointChanges) {
        graph.setConnectionWaypoints(chg.connId, chg.oldWaypoints);
        graph.setConnectionLabelWaypoint(chg.connId, chg.oldLabelIdx);
    }
    for (const auto& [key, data] : m_removedCrossingWaypoints) {
        graph.setCrossingWaypoints(key, data);
    }
    graph.updateWireStates();
}

void SetSubgraphMembershipCommand::execute(FactoryGraph& graph) {
    if (!m_executed) {
        if (m_targetSubgraphId != kRootSubgraphId && graph.getSubgraph(m_targetSubgraphId) == nullptr) {
            return;
        }

        // Filter valid subgraphs (reject cycles and no-op same-parent moves)
        std::unordered_set<uint64_t> candidateSgSet;
        std::vector<uint64_t> validSubgraphs;
        for (uint64_t sgId : m_inputSubgraphIds) {
            const Subgraph* sg = graph.getSubgraph(sgId);
            if (!sg) continue;
            if (sg->parent_id == m_targetSubgraphId) continue;
            if (m_targetSubgraphId == sgId || graph.isSubgraphDescendantOf(m_targetSubgraphId, sgId)) {
                continue;
            }
            if (candidateSgSet.insert(sgId).second) {
                validSubgraphs.push_back(sgId);
            }
        }
        // Drop subgraphs whose ancestor is also in validSubgraphs
        validSubgraphs.erase(
            std::remove_if(validSubgraphs.begin(), validSubgraphs.end(), [&](uint64_t sgId) {
                for (uint64_t other : candidateSgSet) {
                    if (other != sgId && graph.isSubgraphDescendantOf(sgId, other)) {
                        return true;
                    }
                }
                return false;
            }),
            validSubgraphs.end());
        std::sort(validSubgraphs.begin(), validSubgraphs.end());
        std::unordered_set<uint64_t> movedSgSet(validSubgraphs.begin(), validSubgraphs.end());

        // Filter valid nodes (skip no-op moves and nodes already inside a moved subgraph)
        std::unordered_set<uint64_t> movedNodeSet;
        std::vector<uint64_t> validNodes;
        for (uint64_t nid : m_inputNodeIds) {
            const Node* n = graph.getNode(nid);
            if (!n || n->subgraph_id == m_targetSubgraphId) continue;
            bool insideMovedSg = false;
            for (uint64_t sgId : validSubgraphs) {
                if (graph.isNodeInSubgraphSubtree(nid, sgId)) {
                    insideMovedSg = true;
                    break;
                }
            }
            if (insideMovedSg) continue;
            if (movedNodeSet.insert(nid).second) {
                validNodes.push_back(nid);
            }
        }
        std::sort(validNodes.begin(), validNodes.end());

        if (validNodes.empty() && validSubgraphs.empty()) {
            return;
        }

        // Compute placement delta (Subgraphs spec §6.2: right of target AABB + 60 px, or centered at (0,0))
        AabbAccum movedBounds;
        for (uint64_t nid : validNodes) {
            const Node* n = graph.getNode(nid);
            movedBounds.addBox(n->position, effectiveNodeSize(*n));
        }
        for (uint64_t sgId : validSubgraphs) {
            const Subgraph* sg = graph.getSubgraph(sgId);
            movedBounds.addBox(sg->position, effectiveSubgraphSize(*sg));
        }

        AabbAccum targetBounds;
        for (uint64_t nid : graph.getDirectChildNodes(m_targetSubgraphId)) {
            if (movedNodeSet.count(nid) > 0) continue;
            if (const Node* n = graph.getNode(nid)) {
                targetBounds.addBox(n->position, effectiveNodeSize(*n));
            }
        }
        for (uint64_t sgId : graph.getDirectChildSubgraphs(m_targetSubgraphId)) {
            if (movedSgSet.count(sgId) > 0) continue;
            if (const Subgraph* sg = graph.getSubgraph(sgId)) {
                targetBounds.addBox(sg->position, effectiveSubgraphSize(*sg));
            }
        }

        Vec2 delta{0.0f, 0.0f};
        if (m_positionDeltaOverride.has_value() && m_positionDeltaOverride->isFinite()) {
            delta = *m_positionDeltaOverride;
        } else {
            // Check whether every moved item originates inside a single direct child subgraph
            // of m_targetSubgraphId (e.g., "Move to Parent" from inside a subgraph). If so,
            // anchor placement directly beside that subgraph's card on the flow-appropriate side
            // rather than far off at the global parent-canvas AABB corner.
            auto findAnchorChildUnderTarget = [&](uint64_t sgId) -> uint64_t {
                uint64_t cur = sgId;
                const size_t maxSteps = graph.getSubgraphs().size() + 1;
                for (size_t step = 0; step < maxSteps && cur != kRootSubgraphId; ++step) {
                    const Subgraph* sg = graph.getSubgraph(cur);
                    if (!sg) return kRootSubgraphId;
                    if (sg->parent_id == m_targetSubgraphId) {
                        return cur;
                    }
                    cur = sg->parent_id;
                }
                return kRootSubgraphId;
            };

            uint64_t anchorSgId = kRootSubgraphId;
            bool hasCommonAnchor = true;
            for (uint64_t nid : validNodes) {
                const Node* n = graph.getNode(nid);
                const uint64_t a = n ? findAnchorChildUnderTarget(n->subgraph_id) : kRootSubgraphId;
                if (a == kRootSubgraphId) {
                    hasCommonAnchor = false;
                    break;
                }
                if (anchorSgId == kRootSubgraphId) {
                    anchorSgId = a;
                } else if (anchorSgId != a) {
                    hasCommonAnchor = false;
                    break;
                }
            }
            if (hasCommonAnchor) {
                for (uint64_t sgId : validSubgraphs) {
                    const Subgraph* sg = graph.getSubgraph(sgId);
                    const uint64_t a = sg ? findAnchorChildUnderTarget(sg->parent_id) : kRootSubgraphId;
                    if (a == kRootSubgraphId) {
                        hasCommonAnchor = false;
                        break;
                    }
                    if (anchorSgId == kRootSubgraphId) {
                        anchorSgId = a;
                    } else if (anchorSgId != a) {
                        hasCommonAnchor = false;
                        break;
                    }
                }
            }

            const Subgraph* anchorSg = (hasCommonAnchor && anchorSgId != kRootSubgraphId &&
                                        movedSgSet.count(anchorSgId) == 0)
                ? graph.getSubgraph(anchorSgId)
                : nullptr;

            if (anchorSg != nullptr && movedBounds.valid) {
                std::unordered_set<uint64_t> movedSubtreeNodes(movedNodeSet.begin(), movedNodeSet.end());
                if (!validSubgraphs.empty()) {
                    for (const Node& n : graph.getNodes()) {
                        for (uint64_t sgId : validSubgraphs) {
                            if (graph.isNodeInSubgraphSubtree(n.id, sgId)) {
                                movedSubtreeNodes.insert(n.id);
                                break;
                            }
                        }
                    }
                }

                size_t feedsIntoAnchor = 0;
                size_t fedFromAnchor = 0;
                for (const Connection& conn : graph.getConnections()) {
                    const Port* fp = graph.getPort(conn.from_port);
                    const Port* tp = graph.getPort(conn.to_port);
                    if (!fp || !tp) continue;
                    const bool fromMoved = movedSubtreeNodes.count(fp->node_id) > 0;
                    const bool toMoved = movedSubtreeNodes.count(tp->node_id) > 0;
                    if (fromMoved && !toMoved && graph.isNodeInSubgraphSubtree(tp->node_id, anchorSgId)) {
                        ++feedsIntoAnchor;
                    } else if (!fromMoved && toMoved && graph.isNodeInSubgraphSubtree(fp->node_id, anchorSgId)) {
                        ++fedFromAnchor;
                    }
                }

                bool allSources = !validNodes.empty() && validSubgraphs.empty();
                for (uint64_t nid : validNodes) {
                    const Node* n = graph.getNode(nid);
                    if (!n || n->kind != NodeKind::ResourceSource) {
                        allSources = false;
                        break;
                    }
                }

                const bool placeLeft = (feedsIntoAnchor > fedFromAnchor) ||
                                       (feedsIntoAnchor == fedFromAnchor && allSources);

                const Vec2 anchorPos = anchorSg->position.isFinite() ? anchorSg->position : Vec2{0.0f, 0.0f};
                const Vec2 anchorSize = effectiveSubgraphSize(*anchorSg);
                const float movedW = std::max(0.0f, movedBounds.max.x - movedBounds.min.x);
                const float movedH = std::max(0.0f, movedBounds.max.y - movedBounds.min.y);
                constexpr float kParentAnchorGapX = 160.0f;
                constexpr float kSiblingCollisionPad = 16.0f;

                float candX = placeLeft
                    ? (anchorPos.x - kParentAnchorGapX - movedW)
                    : (anchorPos.x + anchorSize.x + kParentAnchorGapX);
                float candY = (anchorPos.y + anchorSize.y * 0.5f) - movedH * 0.5f;

                struct SiblingBox {
                    float x0, y0, x1, y1;
                };
                std::vector<SiblingBox> siblingBoxes;
                for (uint64_t nid : graph.getDirectChildNodes(m_targetSubgraphId)) {
                    if (movedNodeSet.count(nid) > 0) continue;
                    if (const Node* n = graph.getNode(nid)) {
                        const Vec2 p = n->position.isFinite() ? n->position : Vec2{0.0f, 0.0f};
                        const Vec2 s = effectiveNodeSize(*n);
                        siblingBoxes.push_back(SiblingBox{p.x, p.y, p.x + s.x, p.y + s.y});
                    }
                }
                for (uint64_t sgId : graph.getDirectChildSubgraphs(m_targetSubgraphId)) {
                    if (movedSgSet.count(sgId) > 0) continue;
                    if (const Subgraph* sg = graph.getSubgraph(sgId)) {
                        const Vec2 p = sg->position.isFinite() ? sg->position : Vec2{0.0f, 0.0f};
                        const Vec2 s = effectiveSubgraphSize(*sg);
                        siblingBoxes.push_back(SiblingBox{p.x, p.y, p.x + s.x, p.y + s.y});
                    }
                }

                for (int iter = 0; iter < 64; ++iter) {
                    bool overlapped = false;
                    float nextY = candY;
                    for (const SiblingBox& b : siblingBoxes) {
                        const bool hitX = (candX < b.x1 + kSiblingCollisionPad) &&
                                          (candX + movedW + kSiblingCollisionPad > b.x0);
                        const bool hitY = (candY < b.y1 + kSiblingCollisionPad) &&
                                          (candY + movedH + kSiblingCollisionPad > b.y0);
                        if (hitX && hitY) {
                            overlapped = true;
                            nextY = std::max(nextY, b.y1 + kSiblingCollisionPad);
                        }
                    }
                    if (!overlapped) break;
                    candY = nextY;
                }

                delta = Vec2{
                    std::round(candX) - movedBounds.min.x,
                    std::round(candY) - movedBounds.min.y
                };
            } else if (!targetBounds.valid) {
                const Vec2 c = movedBounds.center();
                delta = Vec2{-c.x, -c.y};
            } else {
                delta = Vec2{
                    (targetBounds.max.x + kMoveMembershipGapX) - movedBounds.min.x,
                    targetBounds.min.y - movedBounds.min.y
                };
            }
        }

        std::unordered_map<uint64_t, uint64_t> oldNodeParent;
        std::unordered_map<uint64_t, uint64_t> oldSgParent;

        m_movedNodes.reserve(validNodes.size());
        for (uint64_t nid : validNodes) {
            const Node* n = graph.getNode(nid);
            const Vec2 oldPos = n->position.isFinite() ? n->position : Vec2{0.0f, 0.0f};
            oldNodeParent[nid] = n->subgraph_id;
            m_movedNodes.push_back(ItemMove{nid, n->subgraph_id, oldPos, oldPos + delta});
        }

        m_movedSubgraphs.reserve(validSubgraphs.size());
        for (uint64_t sgId : validSubgraphs) {
            const Subgraph* sg = graph.getSubgraph(sgId);
            const Vec2 oldPos = sg->position.isFinite() ? sg->position : Vec2{0.0f, 0.0f};
            oldSgParent[sgId] = sg->parent_id;
            m_movedSubgraphs.push_back(ItemMove{sgId, sg->parent_id, oldPos, oldPos + delta});
        }

        // Snapshot affected Connection::waypoints BEFORE reparenting
        for (const Connection& conn : graph.getConnections()) {
            if (conn.waypoints.empty()) continue;
            const Port* fp = graph.getPort(conn.from_port);
            const Port* tp = graph.getPort(conn.to_port);
            if (!fp || !tp) continue;
            const Node* fn = graph.getNode(fp->node_id);
            const Node* tn = graph.getNode(tp->node_id);
            if (!fn || !tn) continue;

            const bool fromMoved = movedNodeSet.count(fn->id) > 0;
            const bool toMoved = movedNodeSet.count(tn->id) > 0;
            if (!fromMoved && !toMoved) continue;

            const uint64_t oldFromSg = fn->subgraph_id;
            const uint64_t oldToSg = tn->subgraph_id;
            const uint64_t newFromSg = fromMoved ? m_targetSubgraphId : oldFromSg;
            const uint64_t newToSg = toMoved ? m_targetSubgraphId : oldToSg;

            if (fromMoved && toMoved && oldFromSg == oldToSg) {
                ConnWaypointChange chg;
                chg.connId = conn.id;
                chg.oldWaypoints = conn.waypoints;
                chg.oldLabelIdx = conn.label_waypoint_index;
                chg.newWaypoints = translateWaypoints(conn.waypoints, delta);
                chg.newLabelIdx = conn.label_waypoint_index;
                m_connWaypointChanges.push_back(std::move(chg));
            } else if (oldFromSg == oldToSg && newFromSg != newToSg) {
                ConnWaypointChange chg;
                chg.connId = conn.id;
                chg.oldWaypoints = conn.waypoints;
                chg.oldLabelIdx = conn.label_waypoint_index;
                m_connWaypointChanges.push_back(std::move(chg));
            }
        }

        // Snapshot affected CrossingWaypointData BEFORE reparenting
        auto endpointOldParent = [&](const VisualEndpointKey& ep) -> std::optional<uint64_t> {
            if (ep.kind == VisualEndpointKind::RealPort) {
                const Port* p = graph.getPort(ep.id);
                if (!p) return std::nullopt;
                auto it = oldNodeParent.find(p->node_id);
                return (it != oldNodeParent.end()) ? std::optional<uint64_t>(it->second) : std::nullopt;
            }
            if (ep.kind == VisualEndpointKind::SubgraphProxyPin) {
                auto it = oldSgParent.find(ep.id);
                return (it != oldSgParent.end()) ? std::optional<uint64_t>(it->second) : std::nullopt;
            }
            return std::nullopt;
        };

        std::vector<std::pair<CrossingWaypointKey, CrossingWaypointData>> allCrossing(
            graph.getAllCrossingWaypoints().begin(), graph.getAllCrossingWaypoints().end());
        for (const auto& [key, data] : allCrossing) {
            const auto fromOldP = endpointOldParent(key.from);
            const auto toOldP = endpointOldParent(key.to);
            const bool fromMovedFromHere = fromOldP.has_value() && *fromOldP == key.canvas_subgraph_id;
            const bool toMovedFromHere = toOldP.has_value() && *toOldP == key.canvas_subgraph_id;
            if (!fromMovedFromHere && !toMovedFromHere) continue;

            m_removedCrossingWaypoints.emplace_back(key, data);
            if (fromMovedFromHere && toMovedFromHere) {
                CrossingWaypointKey migratedKey{m_targetSubgraphId, key.from, key.to};
                CrossingWaypointData migratedData = translateCrossingData(data, delta);
                m_migratedCrossingWaypoints.emplace_back(std::move(migratedKey), std::move(migratedData));
            }
        }

        // Apply all mutations
        for (const auto& mn : m_movedNodes) {
            graph.setNodeSubgraph(mn.id, m_targetSubgraphId);
            graph.setNodePosition(mn.id, mn.newPos);
        }
        for (const auto& ms : m_movedSubgraphs) {
            graph.setSubgraphParent(ms.id, m_targetSubgraphId);
            graph.setSubgraphPosition(ms.id, ms.newPos);
        }
        for (const auto& chg : m_connWaypointChanges) {
            if (chg.newWaypoints.empty()) {
                graph.clearConnectionWaypoints(chg.connId);
            } else {
                graph.setConnectionWaypoints(chg.connId, chg.newWaypoints);
                graph.setConnectionLabelWaypoint(chg.connId, chg.newLabelIdx);
            }
        }
        for (const auto& [key, _] : m_removedCrossingWaypoints) {
            graph.clearCrossingWaypoints(key);
        }
        for (const auto& [key, data] : m_migratedCrossingWaypoints) {
            graph.setCrossingWaypoints(key, data);
        }
        graph.updateWireStates();
        m_executed = true;
    } else {
        for (const auto& mn : m_movedNodes) {
            graph.setNodeSubgraph(mn.id, m_targetSubgraphId);
            graph.setNodePosition(mn.id, mn.newPos);
        }
        for (const auto& ms : m_movedSubgraphs) {
            graph.setSubgraphParent(ms.id, m_targetSubgraphId);
            graph.setSubgraphPosition(ms.id, ms.newPos);
        }
        for (const auto& chg : m_connWaypointChanges) {
            if (chg.newWaypoints.empty()) {
                graph.clearConnectionWaypoints(chg.connId);
            } else {
                graph.setConnectionWaypoints(chg.connId, chg.newWaypoints);
                graph.setConnectionLabelWaypoint(chg.connId, chg.newLabelIdx);
            }
        }
        for (const auto& [key, _] : m_removedCrossingWaypoints) {
            graph.clearCrossingWaypoints(key);
        }
        for (const auto& [key, data] : m_migratedCrossingWaypoints) {
            graph.setCrossingWaypoints(key, data);
        }
        graph.updateWireStates();
    }
}

void SetSubgraphMembershipCommand::undo(FactoryGraph& graph) {
    if (!m_executed) return;
    for (const auto& [key, _] : m_migratedCrossingWaypoints) {
        graph.clearCrossingWaypoints(key);
    }
    for (const auto& mn : m_movedNodes) {
        graph.setNodeSubgraph(mn.id, mn.oldParentId);
        graph.setNodePosition(mn.id, mn.oldPos);
    }
    for (const auto& ms : m_movedSubgraphs) {
        graph.setSubgraphParent(ms.id, ms.oldParentId);
        graph.setSubgraphPosition(ms.id, ms.oldPos);
    }
    for (const auto& chg : m_connWaypointChanges) {
        graph.setConnectionWaypoints(chg.connId, chg.oldWaypoints);
        graph.setConnectionLabelWaypoint(chg.connId, chg.oldLabelIdx);
    }
    for (const auto& [key, data] : m_removedCrossingWaypoints) {
        graph.setCrossingWaypoints(key, data);
    }
    graph.updateWireStates();
}

void DeleteSubgraphCommand::execute(FactoryGraph& graph) {
    if (!m_executed) {
        const Subgraph* rootSg = graph.getSubgraph(m_subgraphId);
        if (!rootSg) return;
        m_subgraphName = rootSg->name;

        // Top-down list of all subgraphs in the deleted subtree
        m_deletedSubgraphs.push_back(*rootSg);
        std::unordered_set<uint64_t> deletedSgSet{m_subgraphId};
        for (uint64_t descSgId : graph.collectSubgraphDescendantSubgraphs(m_subgraphId)) {
            if (const Subgraph* descSg = graph.getSubgraph(descSgId)) {
                m_deletedSubgraphs.push_back(*descSg);
                deletedSgSet.insert(descSgId);
            }
        }

        // All descendant nodes, their ports, and all touching connections
        std::unordered_set<uint64_t> deletedPortSet;
        std::unordered_set<uint64_t> recordedConnIds;
        for (uint64_t nid : graph.collectSubgraphDescendantNodes(m_subgraphId)) {
            const Node* n = graph.getNode(nid);
            if (!n) continue;
            m_deletedNodes.push_back(*n);
            auto recordPorts = [&](const std::vector<uint64_t>& portIds) {
                for (uint64_t pid : portIds) {
                    if (const Port* p = graph.getPort(pid)) {
                        m_deletedPortsByNode.insert({nid, *p});
                        deletedPortSet.insert(pid);
                    }
                    for (Connection* c : graph.getConnectionsForPort(pid)) {
                        if (c && recordedConnIds.insert(c->id).second) {
                            m_deletedConnections.push_back(*c);
                        }
                    }
                }
            };
            recordPorts(n->input_ports);
            recordPorts(n->output_ports);
        }

        // Snapshot crossing waypoints owned by or referencing deleted entities
        auto endpointDeleted = [&](const VisualEndpointKey& ep) -> bool {
            if (ep.kind == VisualEndpointKind::SubgraphProxyPin) {
                return deletedSgSet.count(ep.id) > 0;
            }
            return deletedPortSet.count(ep.id) > 0;
        };

        for (const auto& [key, data] : graph.getAllCrossingWaypoints()) {
            if (deletedSgSet.count(key.canvas_subgraph_id) > 0 ||
                endpointDeleted(key.from) ||
                endpointDeleted(key.to)) {
                m_deletedCrossingWaypoints.emplace_back(key, data);
            }
        }

        // Snapshot portal positions on surviving subgraphs referencing deleted peer ports
        for (const Subgraph& sg : graph.getSubgraphs()) {
            if (deletedSgSet.count(sg.id) > 0) continue;
            for (const auto& [peerPortId, pos] : sg.portal_positions) {
                if (deletedPortSet.count(peerPortId) > 0) {
                    m_deletedExternalPortals.push_back(ExternalPortalEntry{sg.id, peerPortId, pos});
                }
            }
        }

        m_executed = true;
    }

    for (const auto& [key, _] : m_deletedCrossingWaypoints) {
        graph.clearCrossingWaypoints(key);
    }
    for (const auto& ep : m_deletedExternalPortals) {
        graph.eraseSubgraphPortalPosition(ep.subgraphId, ep.peerPortId);
    }
    for (const auto& node : m_deletedNodes) {
        graph.removeNode(node.id);
    }
    for (auto it = m_deletedSubgraphs.rbegin(); it != m_deletedSubgraphs.rend(); ++it) {
        graph.removeSubgraph(it->id);
    }
}

void DeleteSubgraphCommand::undo(FactoryGraph& graph) {
    if (!m_executed) return;
    for (const auto& sg : m_deletedSubgraphs) {
        graph.restoreSubgraph(sg);
    }
    for (const auto& node : m_deletedNodes) {
        std::vector<Port> ports;
        auto range = m_deletedPortsByNode.equal_range(node.id);
        for (auto it = range.first; it != range.second; ++it) {
            ports.push_back(it->second);
        }
        graph.restoreNode(node, ports);
    }
    for (const auto& conn : m_deletedConnections) {
        graph.restoreConnection(conn);
    }
    for (const auto& [key, data] : m_deletedCrossingWaypoints) {
        graph.setCrossingWaypoints(key, data);
    }
    for (const auto& ep : m_deletedExternalPortals) {
        graph.setSubgraphPortalPosition(ep.subgraphId, ep.peerPortId, ep.position);
    }
    graph.updateWireStates();
}

void MoveSubgraphCommand::execute(FactoryGraph& graph) {
    graph.setSubgraphPosition(m_subgraphId, m_newPosition);
}

void MoveSubgraphCommand::undo(FactoryGraph& graph) {
    graph.setSubgraphPosition(m_subgraphId, m_oldPosition);
}

void MovePortalCommand::execute(FactoryGraph& graph) {
    if (m_newPosition.has_value()) {
        graph.setSubgraphPortalPosition(m_subgraphId, m_peerPortId, *m_newPosition);
    } else {
        graph.eraseSubgraphPortalPosition(m_subgraphId, m_peerPortId);
    }
}

void MovePortalCommand::undo(FactoryGraph& graph) {
    if (m_oldSavedPosition.has_value()) {
        graph.setSubgraphPortalPosition(m_subgraphId, m_peerPortId, *m_oldSavedPosition);
    } else {
        graph.eraseSubgraphPortalPosition(m_subgraphId, m_peerPortId);
    }
}

void RenameSubgraphCommand::execute(FactoryGraph& graph) {
    graph.setSubgraphName(m_subgraphId, m_newName);
}

void RenameSubgraphCommand::undo(FactoryGraph& graph) {
    graph.setSubgraphName(m_subgraphId, m_oldName);
}

void SetSubgraphStyleCommand::execute(FactoryGraph& graph) {
    if (m_newAccentColor.has_value()) {
        graph.setSubgraphAccentColor(m_subgraphId, *m_newAccentColor);
    }
    if (m_newIcon.has_value()) {
        graph.setSubgraphIcon(m_subgraphId, *m_newIcon);
    }
    if (m_newHideUnwiredPins.has_value()) {
        graph.setSubgraphHideUnwiredPins(m_subgraphId, *m_newHideUnwiredPins);
    }
}

void SetSubgraphStyleCommand::undo(FactoryGraph& graph) {
    if (m_oldAccentColor.has_value()) {
        graph.setSubgraphAccentColor(m_subgraphId, *m_oldAccentColor);
    }
    if (m_oldIcon.has_value()) {
        graph.setSubgraphIcon(m_subgraphId, *m_oldIcon);
    }
    if (m_oldHideUnwiredPins.has_value()) {
        graph.setSubgraphHideUnwiredPins(m_subgraphId, *m_oldHideUnwiredPins);
    }
}

void ToggleSubgraphMutedCommand::execute(FactoryGraph& graph) {
    graph.setSubgraphMuted(m_subgraphId, m_newMuted);
}

void ToggleSubgraphMutedCommand::undo(FactoryGraph& graph) {
    graph.setSubgraphMuted(m_subgraphId, m_oldMuted);
}

void SetCrossingWaypointsCommand::execute(FactoryGraph& graph) {
    if (m_newData.has_value() && !m_newData->waypoints.empty()) {
        graph.setCrossingWaypoints(m_key, *m_newData);
    } else {
        graph.clearCrossingWaypoints(m_key);
    }
}

void SetCrossingWaypointsCommand::undo(FactoryGraph& graph) {
    if (m_oldData.has_value() && !m_oldData->waypoints.empty()) {
        graph.setCrossingWaypoints(m_key, *m_oldData);
    } else {
        graph.clearCrossingWaypoints(m_key);
    }
}

void SetNodeLocalOnlyCommand::execute(FactoryGraph& graph) {
    graph.setNodeLocalOnly(m_nodeId, m_newLocalOnly);
}

void SetNodeLocalOnlyCommand::undo(FactoryGraph& graph) {
    graph.setNodeLocalOnly(m_nodeId, m_oldLocalOnly);
}

void ReplaceVirtualStubCommand::execute(FactoryGraph& graph) {
    if (!m_executed) {
        m_savedStubs.clear();
        m_createdConnections.clear();
        m_removedCrossingWaypoints.clear();
        m_hasChanges = false;

        auto snapshotStub = [&](uint64_t stubId) -> std::optional<SavedStub> {
            const Node* n = graph.getNode(stubId);
            if (!n || !n->isVirtualTerminal()) return std::nullopt;
            SavedStub st;
            st.node = *n;
            std::unordered_set<uint64_t> seenConn;
            auto capturePorts = [&](const std::vector<uint64_t>& pids) {
                for (uint64_t pid : pids) {
                    if (const Port* p = graph.getPort(pid)) {
                        st.ports.push_back(*p);
                        for (const Connection* c : graph.getConnectionsForPort(pid)) {
                            if (c && seenConn.insert(c->id).second) {
                                st.connections.push_back(*c);
                            }
                        }
                    }
                }
            };
            capturePorts(n->input_ports);
            capturePorts(n->output_ports);
            std::sort(st.connections.begin(), st.connections.end(),
                      [](const Connection& a, const Connection& b) { return a.id < b.id; });
            return st;
        };

        std::vector<uint64_t> fromPorts;
        std::vector<uint64_t> toPorts;

        if (!m_dualStubMode) {
            auto stubOpt = snapshotStub(m_primaryStubNodeId);
            const Port* extPort = graph.getPort(m_externalPortId);
            if (!stubOpt || !extPort) {
                m_executed = true;
                return;
            }
            const bool stubIsSource = (stubOpt->node.kind == NodeKind::ResourceSource);
            if (stubIsSource) {
                if (graph.isInputPort(m_externalPortId)) {
                    m_executed = true;
                    return;
                }
                fromPorts.push_back(m_externalPortId);
                for (const Connection& c : stubOpt->connections) {
                    if (c.state != WireState::INVALID &&
                        !stubOpt->node.output_ports.empty() &&
                        c.from_port == stubOpt->node.output_ports[0]) {
                        toPorts.push_back(c.to_port);
                    }
                }
            } else {
                if (!graph.isInputPort(m_externalPortId)) {
                    m_executed = true;
                    return;
                }
                toPorts.push_back(m_externalPortId);
                for (const Connection& c : stubOpt->connections) {
                    if (c.state != WireState::INVALID &&
                        !stubOpt->node.input_ports.empty() &&
                        c.to_port == stubOpt->node.input_ports[0]) {
                        fromPorts.push_back(c.from_port);
                    }
                }
            }
            if (fromPorts.empty() || toPorts.empty()) {
                m_executed = true;
                return;
            }
            m_savedStubs.push_back(std::move(*stubOpt));
        } else {
            auto exportOpt = snapshotStub(m_primaryStubNodeId);
            auto importOpt = snapshotStub(m_secondaryStubNodeId);
            if (!exportOpt || !importOpt ||
                exportOpt->node.kind != NodeKind::ResourceSink ||
                importOpt->node.kind != NodeKind::ResourceSource) {
                m_executed = true;
                return;
            }
            for (const Connection& c : exportOpt->connections) {
                if (c.state != WireState::INVALID &&
                    !exportOpt->node.input_ports.empty() &&
                    c.to_port == exportOpt->node.input_ports[0]) {
                    fromPorts.push_back(c.from_port);
                }
            }
            for (const Connection& c : importOpt->connections) {
                if (c.state != WireState::INVALID &&
                    !importOpt->node.output_ports.empty() &&
                    c.from_port == importOpt->node.output_ports[0]) {
                    toPorts.push_back(c.to_port);
                }
            }
            if (fromPorts.empty() || toPorts.empty()) {
                m_executed = true;
                return;
            }
            m_savedStubs.push_back(std::move(*exportOpt));
            m_savedStubs.push_back(std::move(*importOpt));
        }

        auto dedupSort = [](std::vector<uint64_t>& v) {
            std::sort(v.begin(), v.end());
            v.erase(std::unique(v.begin(), v.end()), v.end());
        };
        dedupSort(fromPorts);
        dedupSort(toPorts);

        // Snapshot any crossing waypoints referencing the removed stub ports
        std::unordered_set<uint64_t> removedPortIds;
        for (const SavedStub& st : m_savedStubs) {
            for (const Port& p : st.ports) {
                removedPortIds.insert(p.id);
            }
        }
        auto epUsesRemovedPort = [&](const VisualEndpointKey& ep) {
            return (ep.kind == VisualEndpointKind::RealPort ||
                    ep.kind == VisualEndpointKind::BoundaryPortal) &&
                   removedPortIds.count(ep.id) > 0;
        };
        for (const auto& [k, d] : graph.getAllCrossingWaypoints()) {
            if (epUsesRemovedPort(k.from) || epUsesRemovedPort(k.to)) {
                m_removedCrossingWaypoints.emplace_back(k, d);
            }
        }
        for (const auto& [k, _] : m_removedCrossingWaypoints) {
            graph.clearCrossingWaypoints(k);
        }

        // Remove stub node(s)
        for (const SavedStub& st : m_savedStubs) {
            graph.removeNode(st.node.id);
        }

        // Create direct real connections
        for (uint64_t fp : fromPorts) {
            for (uint64_t tp : toPorts) {
                if (!graph.connectionExists(fp, tp)) {
                    const uint64_t cid = graph.addConnection(fp, tp);
                    if (cid != static_cast<uint64_t>(-1)) {
                        if (const Connection* c = graph.getConnection(cid)) {
                            m_createdConnections.push_back(*c);
                        }
                    }
                }
            }
        }

        graph.updateWireStates();
        m_hasChanges = true;
        m_executed = true;
    } else if (m_hasChanges) {
        for (const auto& [k, _] : m_removedCrossingWaypoints) {
            graph.clearCrossingWaypoints(k);
        }
        for (const SavedStub& st : m_savedStubs) {
            graph.removeNode(st.node.id);
        }
        for (const Connection& c : m_createdConnections) {
            graph.restoreConnection(c);
        }
        graph.updateWireStates();
    }
}

void ReplaceVirtualStubCommand::undo(FactoryGraph& graph) {
    if (!m_hasChanges) return;

    for (const Connection& c : m_createdConnections) {
        graph.removeConnection(c.from_port, c.to_port);
    }
    for (const SavedStub& st : m_savedStubs) {
        graph.restoreNode(st.node, st.ports);
    }
    for (const SavedStub& st : m_savedStubs) {
        for (const Connection& c : st.connections) {
            graph.restoreConnection(c);
        }
    }
    for (const auto& [k, d] : m_removedCrossingWaypoints) {
        graph.setCrossingWaypoints(k, d);
    }
    graph.updateWireStates();
}

void DetachPortalToVirtualTerminalCommand::execute(FactoryGraph& graph) {
    if (!m_executed) {
        m_removedConnections.clear();
        m_oldSavedPortalPos.reset();
        m_removedCrossingWaypoints.clear();
        m_createdPorts.clear();
        m_createdConnections.clear();
        m_hasChanges = false;

        const Subgraph* sg = (m_subgraphId != kRootSubgraphId) ? graph.getSubgraph(m_subgraphId) : nullptr;
        const Port* peerPort = graph.getPort(m_peerPortId);
        if (!sg || !peerPort || peerPort->resource_key.empty()) {
            m_executed = true;
            return;
        }
        const bool isIncoming = !graph.isInputPort(m_peerPortId);
        const std::string resKey = peerPort->resource_key;

        std::vector<uint64_t> innerPortIds;
        for (const Connection* c : graph.getConnectionsForPort(m_peerPortId)) {
            if (!c) continue;
            const uint64_t innerPid = isIncoming ? c->to_port : c->from_port;
            const Port* innerP = graph.getPort(innerPid);
            if (!innerP || !graph.isNodeInSubgraphSubtree(innerP->node_id, m_subgraphId)) {
                continue;
            }
            m_removedConnections.push_back(*c);
            if (c->state != WireState::INVALID) {
                innerPortIds.push_back(innerPid);
            }
        }
        if (m_removedConnections.empty()) {
            m_executed = true;
            return;
        }

        std::sort(m_removedConnections.begin(), m_removedConnections.end(),
                  [](const Connection& a, const Connection& b) { return a.id < b.id; });
        std::sort(innerPortIds.begin(), innerPortIds.end());
        innerPortIds.erase(std::unique(innerPortIds.begin(), innerPortIds.end()), innerPortIds.end());

        if (auto it = sg->portal_positions.find(m_peerPortId); it != sg->portal_positions.end()) {
            m_oldSavedPortalPos = it->second;
        }
        for (const auto& [k, d] : graph.getAllCrossingWaypoints()) {
            const bool touchesPortal =
                (k.canvas_subgraph_id == m_subgraphId) &&
                ((k.from.kind == VisualEndpointKind::BoundaryPortal && k.from.id == m_peerPortId) ||
                 (k.to.kind == VisualEndpointKind::BoundaryPortal && k.to.id == m_peerPortId));
            if (touchesPortal) {
                m_removedCrossingWaypoints.emplace_back(k, d);
            }
        }

        // Remove crossing connections, portal position & portal crossing waypoints
        for (const Connection& c : m_removedConnections) {
            graph.removeConnection(c.from_port, c.to_port);
        }
        graph.eraseSubgraphPortalPosition(m_subgraphId, m_peerPortId);
        for (const auto& [k, _] : m_removedCrossingWaypoints) {
            graph.clearCrossingWaypoints(k);
        }

        // Create local virtual terminal at the portal's canvas position
        const NodeKind kind = isIncoming ? NodeKind::ResourceSource : NodeKind::ResourceSink;
        const uint64_t newNodeId = graph.addVirtualNode(kind, resKey);
        if (newNodeId == static_cast<uint64_t>(-1)) {
            m_executed = true;
            return;
        }
        graph.setNodeSubgraph(newNodeId, m_subgraphId);
        graph.setNodePosition(newNodeId, m_spawnPos);

        const Node* createdNodePtr = graph.getNode(newNodeId);
        if (!createdNodePtr) {
            m_executed = true;
            return;
        }
        const auto& termPorts = isIncoming ? createdNodePtr->output_ports : createdNodePtr->input_ports;
        const uint64_t termPortId = termPorts.empty() ? static_cast<uint64_t>(-1) : termPorts.front();

        if (termPortId != static_cast<uint64_t>(-1)) {
            for (uint64_t innerPid : innerPortIds) {
                const uint64_t fromP = isIncoming ? termPortId : innerPid;
                const uint64_t toP = isIncoming ? innerPid : termPortId;
                const uint64_t cid = graph.addConnection(fromP, toP);
                if (cid != static_cast<uint64_t>(-1)) {
                    if (const Connection* c = graph.getConnection(cid)) {
                        m_createdConnections.push_back(*c);
                    }
                }
            }
        }

        createdNodePtr = graph.getNode(newNodeId);
        m_createdNode = *createdNodePtr;
        for (uint64_t pid : createdNodePtr->input_ports) {
            if (const Port* p = graph.getPort(pid)) m_createdPorts.push_back(*p);
        }
        for (uint64_t pid : createdNodePtr->output_ports) {
            if (const Port* p = graph.getPort(pid)) m_createdPorts.push_back(*p);
        }

        graph.updateWireStates();
        m_hasChanges = true;
        m_executed = true;
    } else if (m_hasChanges) {
        for (const Connection& c : m_removedConnections) {
            graph.removeConnection(c.from_port, c.to_port);
        }
        graph.eraseSubgraphPortalPosition(m_subgraphId, m_peerPortId);
        for (const auto& [k, _] : m_removedCrossingWaypoints) {
            graph.clearCrossingWaypoints(k);
        }
        graph.restoreNode(m_createdNode, m_createdPorts);
        for (const Connection& c : m_createdConnections) {
            graph.restoreConnection(c);
        }
        graph.updateWireStates();
    }
}

void DetachPortalToVirtualTerminalCommand::undo(FactoryGraph& graph) {
    if (!m_hasChanges) return;

    graph.removeNode(m_createdNode.id);
    for (const Connection& c : m_removedConnections) {
        graph.restoreConnection(c);
    }
    if (m_oldSavedPortalPos.has_value()) {
        graph.setSubgraphPortalPosition(m_subgraphId, m_peerPortId, *m_oldSavedPortalPos);
    }
    for (const auto& [k, d] : m_removedCrossingWaypoints) {
        graph.setCrossingWaypoints(k, d);
    }
    graph.updateWireStates();
}

PlaceGeneratedGraphCommand::PlaceGeneratedGraphCommand(
    const FactoryGraph& previewGraph,
    uint64_t targetSubgraphId,
    bool wrapAsSubgraph,
    std::optional<Vec2> anchorOverride,
    std::string subgraphNameOverride,
    NodeDensity layoutDensity)
    : m_targetSubgraphId(targetSubgraphId),
      m_wrapAsSubgraph(wrapAsSubgraph),
      m_anchorOverride(anchorOverride),
      m_subgraphName(std::move(subgraphNameOverride)),
      m_layoutDensity(layoutDensity) {
    m_srcNodes = previewGraph.getNodes();
    std::sort(m_srcNodes.begin(), m_srcNodes.end(), [](const Node& a, const Node& b) {
        return a.id < b.id;
    });

    for (const Port& p : previewGraph.getPorts()) {
        m_srcPorts.emplace(p.id, p);
    }

    m_srcConnections = previewGraph.getConnections();
    std::sort(m_srcConnections.begin(), m_srcConnections.end(), [](const Connection& a, const Connection& b) {
        return a.id < b.id;
    });

    const auto& pkg = previewGraph.getGameData();
    bool hasBounds = false;
    std::vector<uint64_t> allNodeIds;
    allNodeIds.reserve(m_srcNodes.size());
    for (const Node& n : m_srcNodes) {
        allNodeIds.push_back(n.id);
        const Vec2 pos = n.position.isFinite() ? n.position : Vec2{0.0f, 0.0f};
        const Vec2 sz = computeNodeLayout(n, pkg, m_layoutDensity, previewGraph.getNodeEval(n.id)).size;
        const Rect r{pos, Vec2{pos.x + std::max(0.0f, sz.x), pos.y + std::max(0.0f, sz.y)}};
        if (!hasBounds) {
            m_previewBounds = r;
            hasBounds = true;
        } else {
            m_previewBounds.min.x = std::min(m_previewBounds.min.x, r.min.x);
            m_previewBounds.min.y = std::min(m_previewBounds.min.y, r.min.y);
            m_previewBounds.max.x = std::max(m_previewBounds.max.x, r.max.x);
            m_previewBounds.max.y = std::max(m_previewBounds.max.y, r.max.y);
        }
    }

    if (m_wrapAsSubgraph && m_subgraphName.empty()) {
        m_subgraphName = proposeSubgraphName(previewGraph, kRootSubgraphId, allNodeIds);
        if (m_subgraphName.empty()) {
            m_subgraphName = "Generated Line";
        }
    }
}

void PlaceGeneratedGraphCommand::execute(FactoryGraph& graph) {
    if (ed::GetCurrentEditor() != nullptr) {
        ed::ClearSelection();
    }

    if (!m_executed) {
        if (m_srcNodes.empty()) {
            m_executed = true;
            return;
        }

        const uint64_t resolvedTargetSg =
            (m_targetSubgraphId == kRootSubgraphId || graph.getSubgraph(m_targetSubgraphId) != nullptr)
                ? m_targetSubgraphId
                : kRootSubgraphId;

        const Vec2 anchor = m_anchorOverride.has_value()
            ? *m_anchorOverride
            : computeFreePlacementAnchor(graph, resolvedTargetSg, m_previewBounds, m_layoutDensity);

        uint64_t destSubgraphId = resolvedTargetSg;
        Vec2 nodeDelta{0.0f, 0.0f};

        if (m_wrapAsSubgraph) {
            const uint64_t newSgId = graph.addSubgraph(m_subgraphName, resolvedTargetSg, anchor);
            if (newSgId == kRootSubgraphId) {
                m_executed = true;
                return;
            }
            if (Subgraph* createdSg = graph.getSubgraph(newSgId)) {
                createdSg->camera.initialized = false;
                m_createdSubgraph = *createdSg;
                m_hasCreatedSubgraph = true;
            }
            destSubgraphId = newSgId;
            nodeDelta = Vec2{-m_previewBounds.min.x, -m_previewBounds.min.y};
        } else {
            nodeDelta = Vec2{anchor.x - m_previewBounds.min.x, anchor.y - m_previewBounds.min.y};
        }

        std::unordered_map<uint64_t, uint64_t> oldToNewNode;
        std::unordered_map<uint64_t, uint64_t> oldToNewPort;

        for (const Node& srcNode : m_srcNodes) {
            uint64_t newId = static_cast<uint64_t>(-1);
            if (srcNode.isVirtualTerminal()) {
                newId = graph.addVirtualNode(srcNode.kind, srcNode.virtual_resource_key, srcNode.name);
            } else {
                newId = graph.addNode(srcNode.name, srcNode.selected_recipe_key, srcNode.machine_key);
            }
            if (newId == static_cast<uint64_t>(-1)) {
                continue;
            }

            if (!srcNode.isVirtualTerminal()) {
                for (const auto& [paramId, paramVal] : srcNode.params) {
                    if (srcNode.param_exprs.find(paramId) == srcNode.param_exprs.end()) {
                        graph.setNodeParam(newId, paramId, paramVal);
                    }
                }
                for (const auto& [paramId, paramExpr] : srcNode.param_exprs) {
                    graph.setNodeParamExpr(newId, paramId, paramExpr);
                }
                if (!srcNode.machine_constraint_expr.empty()) {
                    graph.setNodeMachineConstraintExpr(newId, srcNode.machine_constraint_expr, srcNode.machine_constraint_mode);
                } else if (srcNode.machine_constraint >= 0.0 && std::isfinite(srcNode.machine_constraint)) {
                    graph.setNodeMachineConstraint(newId, srcNode.machine_constraint, srcNode.machine_constraint_mode);
                } else if (srcNode.machine_constraint_mode != ConstraintMode::AUTO) {
                    graph.setNodeMachineConstraintMode(newId, srcNode.machine_constraint_mode);
                }
            }
            if (destSubgraphId != kRootSubgraphId) {
                graph.setNodeSubgraph(newId, destSubgraphId);
            }
            if (srcNode.muted) {
                graph.setNodeMuted(newId, true);
            }
            if (srcNode.isVirtualTerminal()) {
                graph.setNodeLocalOnly(newId, srcNode.local_only);
            }

            const Vec2 srcPos = srcNode.position.isFinite() ? srcNode.position : Vec2{0.0f, 0.0f};
            graph.setNodePosition(newId, Vec2{srcPos.x + nodeDelta.x, srcPos.y + nodeDelta.y});

            oldToNewNode[srcNode.id] = newId;
            m_createdNodeIds.push_back(newId);
            if (!m_wrapAsSubgraph) {
                m_createdTopLevelNodeIds.push_back(newId);
            }

            Node* newNodePtr = graph.getNode(newId);
            if (!newNodePtr) continue;

            auto mapPorts = [&](const std::vector<uint64_t>& srcList,
                                const std::vector<uint64_t>& dstList) {
                for (size_t i = 0; i < srcList.size(); ++i) {
                    const uint64_t oldPid = srcList[i];
                    auto pit = m_srcPorts.find(oldPid);
                    Port* dstPort = nullptr;
                    if (pit != m_srcPorts.end() && !pit->second.slot_key.empty()) {
                        dstPort = graph.getPortBySlot(newId, pit->second.slot_key);
                    }
                    if (!dstPort && i < dstList.size()) {
                        dstPort = graph.getPort(dstList[i]);
                    }
                    if (!dstPort) continue;

                    oldToNewPort[oldPid] = dstPort->id;
                    if (pit != m_srcPorts.end()) {
                        const Port& sp = pit->second;
                        if (!sp.constraint_expr.empty()) {
                            graph.setPortConstraintExpr(dstPort->id, sp.constraint_expr,
                                                        sp.constraint_expr_unit, sp.constraint_mode);
                        } else if (sp.user_constraint >= 0.0 && std::isfinite(sp.user_constraint)) {
                            graph.setPortConstraint(dstPort->id, sp.user_constraint, sp.constraint_mode);
                        } else if (sp.constraint_mode != ConstraintMode::AUTO) {
                            graph.setPortConstraintMode(dstPort->id, sp.constraint_mode);
                        }
                    }
                }
            };

            mapPorts(srcNode.input_ports, newNodePtr->input_ports);
            mapPorts(srcNode.output_ports, newNodePtr->output_ports);
        }

        graph.evaluateDirtyNodes();

        // Snapshot final nodes & ports
        for (uint64_t newId : m_createdNodeIds) {
            if (const Node* n = graph.getNode(newId)) {
                m_createdNodes.push_back(*n);
                for (uint64_t pid : n->input_ports) {
                    if (const Port* p = graph.getPort(pid)) {
                        m_createdPorts.insert({newId, *p});
                    }
                }
                for (uint64_t pid : n->output_ports) {
                    if (const Port* p = graph.getPort(pid)) {
                        m_createdPorts.insert({newId, *p});
                    }
                }
            }
        }

        // Recreate internal connections with translated waypoints
        for (const Connection& srcConn : m_srcConnections) {
            auto fromIt = oldToNewPort.find(srcConn.from_port);
            auto toIt = oldToNewPort.find(srcConn.to_port);
            if (fromIt == oldToNewPort.end() || toIt == oldToNewPort.end()) continue;

            const uint64_t newConnId = graph.addConnection(fromIt->second, toIt->second);
            if (newConnId == static_cast<uint64_t>(-1)) continue;

            if (!srcConn.waypoints.empty()) {
                std::vector<Vec2> translated;
                translated.reserve(srcConn.waypoints.size());
                std::optional<size_t> translatedLabelIdx;
                for (size_t i = 0; i < srcConn.waypoints.size(); ++i) {
                    const Vec2& wp = srcConn.waypoints[i];
                    if (wp.isFinite()) {
                        if (srcConn.label_waypoint_index.has_value() && *srcConn.label_waypoint_index == i) {
                            translatedLabelIdx = translated.size();
                        }
                        translated.push_back(Vec2{wp.x + nodeDelta.x, wp.y + nodeDelta.y});
                    }
                }
                if (!translated.empty()) {
                    graph.setConnectionWaypoints(newConnId, std::move(translated));
                    if (translatedLabelIdx.has_value()) {
                        graph.setConnectionLabelWaypoint(newConnId, translatedLabelIdx);
                    }
                }
            }

            if (const Connection* c = graph.getConnection(newConnId)) {
                m_createdConnections.push_back(*c);
                m_createdConnectionIds.push_back(newConnId);
            }
        }

        if (m_hasCreatedSubgraph) {
            if (const Subgraph* finalSg = graph.getSubgraph(m_createdSubgraph.id)) {
                m_createdSubgraph = *finalSg;
            }
            if (ed::GetCurrentEditor() != nullptr) {
                ed::SelectNode(IdUtils::toSubgraphNodeId(m_createdSubgraph.id), true);
            }
        } else if (ed::GetCurrentEditor() != nullptr) {
            for (uint64_t nid : m_createdTopLevelNodeIds) {
                ed::SelectNode(IdUtils::toNodeId(nid), true);
            }
        }

        graph.updateWireStates();
        m_hasChanges = !m_createdNodes.empty() || m_hasCreatedSubgraph;
        m_executed = true;
    } else if (m_hasChanges) {
        if (m_hasCreatedSubgraph) {
            graph.restoreSubgraph(m_createdSubgraph);
        }
        for (const Node& node : m_createdNodes) {
            std::vector<Port> ports;
            auto range = m_createdPorts.equal_range(node.id);
            for (auto it = range.first; it != range.second; ++it) {
                ports.push_back(it->second);
            }
            graph.restoreNode(node, ports);
        }
        for (const Connection& conn : m_createdConnections) {
            graph.restoreConnection(conn);
        }
        if (ed::GetCurrentEditor() != nullptr) {
            if (m_hasCreatedSubgraph) {
                ed::SelectNode(IdUtils::toSubgraphNodeId(m_createdSubgraph.id), true);
            } else {
                for (uint64_t nid : m_createdTopLevelNodeIds) {
                    ed::SelectNode(IdUtils::toNodeId(nid), true);
                }
            }
        }
        graph.updateWireStates();
    }
}

void PlaceGeneratedGraphCommand::undo(FactoryGraph& graph) {
    if (!m_hasChanges) return;

    for (auto it = m_createdNodes.rbegin(); it != m_createdNodes.rend(); ++it) {
        graph.removeNode(it->id);
    }
    if (m_hasCreatedSubgraph) {
        graph.removeSubgraph(m_createdSubgraph.id);
    }
    graph.pruneOrphanedRoutingData();
    graph.updateWireStates();
}

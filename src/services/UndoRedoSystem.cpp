#include "UndoRedoSystem.h"
#include "imgui_node_editor.h"
#include "core/graph/FactoryGraph.h"
#include "common/IdUtils.h"
#include <algorithm>
#include <cstdint>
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
        graph.setNodePosition(newNodeId, position);

        connectionData = Connection(-1, -1, -1, "");
        if (fromPort != static_cast<uint64_t>(-1)) {
            Port* fromPortPtr = graph.getPort(fromPort);
            if (fromPortPtr) {
                bool fromInput = graph.isInputPort(fromPortPtr->id);
                Node* newNodePtr = graph.getNode(newNodeId);
                if (newNodePtr) {
                    const auto& ports_on_new_node = fromInput
                                                        ? newNodePtr->output_ports
                                                        : newNodePtr->input_ports;
                    for (uint64_t new_port_id : ports_on_new_node) {
                        Port* newPortPtr = graph.getPort(new_port_id);
                        if (newPortPtr && newPortPtr->active &&
                            newPortPtr->resource_key == fromPortPtr->resource_key) {
                            uint64_t source_id = fromInput ? new_port_id : fromPort;
                            uint64_t target_id = fromInput ? fromPort : new_port_id;
                            uint64_t newConnId = graph.addConnection(source_id, target_id);
                            if (newConnId != static_cast<uint64_t>(-1)) {
                                auto conn = graph.getConnection(newConnId);
                                if (conn) {
                                    connectionData = *conn;
                                }
                            }
                            break;
                        }
                    }
                }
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
        graph.setNodePosition(newNodeId, position);

        connectionData = Connection(-1, -1, -1, "");
        if (fromPort != static_cast<uint64_t>(-1)) {
            Port* fromPortPtr = graph.getPort(fromPort);
            Node* newNodePtr = graph.getNode(newNodeId);
            if (fromPortPtr && newNodePtr) {
                const bool fromInput = graph.isInputPort(fromPortPtr->id);
                const auto& portsOnNewNode = (kind == NodeKind::ResourceSource)
                                                 ? newNodePtr->output_ports
                                                 : newNodePtr->input_ports;
                if (!portsOnNewNode.empty()) {
                    const uint64_t newPortId = portsOnNewNode.front();
                    const uint64_t sourceId = fromInput ? newPortId : fromPort;
                    const uint64_t targetId = fromInput ? fromPort : newPortId;
                    const uint64_t newConnId = graph.addConnection(sourceId, targetId);
                    if (newConnId != static_cast<uint64_t>(-1)) {
                        if (Connection* conn = graph.getConnection(newConnId)) {
                            connectionData = *conn;
                        }
                    }
                }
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

void PasteCommand::execute(FactoryGraph& graph) {
    if (ed::GetCurrentEditor() != nullptr) {
        ed::ClearSelection();
    }
    if (!executed) {
        if (copy_buffer.isEmpty()) return;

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

        Vec2 originalCenter{0.0f, 0.0f};
        for (const auto& pair : copy_buffer.nodes) {
            const Vec2 pos = pair.second.position.isFinite() ? pair.second.position : Vec2{0.0f, 0.0f};
            originalCenter.x += pos.x;
            originalCenter.y += pos.y;
        }

        Vec2 offset{0.0f, 0.0f};
        if (!copy_buffer.nodes.empty()) {
            const float invCount = 1.0f / static_cast<float>(copy_buffer.nodes.size());
            originalCenter.x *= invCount;
            originalCenter.y *= invCount;
            offset = Vec2{anchor.x - originalCenter.x, anchor.y - originalCenter.y};
        }

        std::unordered_map<uint64_t, uint64_t> nodeIdMap;

        for (const auto& pair : copy_buffer.nodes) {
            uint64_t oldId = pair.first;
            const auto& node = pair.second;
            const Vec2 oldPos = node.position.isFinite() ? node.position : Vec2{0.0f, 0.0f};
            const Vec2 newPos{oldPos.x + offset.x, oldPos.y + offset.y};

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
                if (node.muted) {
                    graph.setNodeMuted(newId, true);
                }
                graph.setNodePosition(newId, newPos);

                newNodePtr = graph.getNode(newId);
                pastedNodes.push_back(*newNodePtr);

                if (ed::GetCurrentEditor() != nullptr) {
                    ed::SelectNode(IdUtils::toNodeId(newId), true);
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
                            }
                        }
                    }
                };

                mapPortList(oldNode.input_ports, newNode->input_ports);
                mapPortList(oldNode.output_ports, newNode->output_ports);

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
                                translated.push_back(Vec2{wp.x + offset.x, wp.y + offset.y});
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
        executed = true;
    } else {
        for (const auto& node : pastedNodes) {
            std::vector<Port> ports;
            auto range = pastedPorts.equal_range(node.id);
            for (auto it = range.first; it != range.second; ++it) {
                ports.push_back(it->second);
            }

            graph.restoreNode(node, ports);
            if (ed::GetCurrentEditor() != nullptr) {
                ed::SelectNode(IdUtils::toNodeId(node.id), true);
            }
        }
        for (const auto& conn : pastedConnections) {
            graph.restoreConnection(conn);
        }
    }
}

void PasteCommand::undo(FactoryGraph& graph) {
    for (const auto& node : pastedNodes) {
        graph.removeNode(node.id);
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
    graph.updateWireStates();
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

        if (!graph.setNodeRecipe(nodeId, newRecipe)) {
            return;
        }

        node = graph.getNode(nodeId);
        if (node) {
            auto recordPorts = [&](const std::vector<uint64_t>& portIds) {
                for (uint64_t pid : portIds) {
                    if (const Port* p = graph.getPort(pid)) {
                        if (!p->slot_key.empty()) {
                            m_addedPortIds[p->slot_key] = p->id;
                        }
                    }
                }
            };
            recordPorts(node->input_ports);
            recordPorts(node->output_ports);
        }

        m_executed = true;
    } else {
        graph.setNodeRecipe(nodeId, newRecipe, m_addedPortIds);
    }
}

void ChangeRecipeCommand::undo(FactoryGraph& graph) {
    if (!m_executed) return;
    restoreNodeSnapshot(graph, nodeId, m_beforeNode, m_beforePorts, m_beforeConnections);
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

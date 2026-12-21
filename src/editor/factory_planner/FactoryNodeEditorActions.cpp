#define IMGUI_DEFINE_MATH_OPERATORS
#include "FactoryNodeEditor.h"
#include "FactoryNodeEditorInternal.h"
#include "imgui.h"
#include "imgui_node_editor.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_set>
#include <utility>

#include "common/CopyBuffer.h"
#include "common/IdUtils.h"
#include "core/graph/NodeLayout.h"
#include "services/NotificationManager.h"
#include "services/SettingsManager.h"

namespace ed = ax::NodeEditor;
using namespace factory_editor_internal;

void FactoryNodeEditor::openReplaceRecipePicker(uint64_t nodeId) {
    if (!m_graph) return;
    const Node* node = m_graph->getNode(nodeId);
    if (!node || node->isVirtualTerminal()) return;
    commitPendingEdits();
    m_selectedPortId = static_cast<uint64_t>(-1);
    m_recipePickerProxyContext.reset();
    m_recipePickerReplaceNodeId = nodeId;
    m_openReplaceRecipePickerDeferred = true;
}

void FactoryNodeEditor::copy(CopyBuffer &copy_buffer) {
    if (!m_context || !m_graph) return;
    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(m_context);
    std::vector<ed::NodeId> selectedNodes;
    selectedNodes.resize(static_cast<size_t>(std::max(0, ed::GetSelectedObjectCount())));
    int nodeCount = ed::GetSelectedNodes(selectedNodes.data(), static_cast<int>(selectedNodes.size()));
    selectedNodes.resize(static_cast<size_t>(std::max(0, nodeCount)));
    ed::SetCurrentEditor(prevCtx);

    if (selectedNodes.empty()) return;

    commitPendingEdits();
    copy_buffer.clear();

    copy_buffer.gameId = m_graph->getGameData().game.id;
    copy_buffer.gameName = m_graph->getGameData().game.name;
    copy_buffer.sourceEditor = this;

    std::unordered_set<uint64_t> allNodeIds;
    std::unordered_set<uint64_t> allSubgraphIds;

    for (const auto &nodeId : selectedNodes) {
        const auto kind = IdUtils::classifyNodeId(nodeId);
        if (kind == IdUtils::NodeIdKind::RealNode) {
            const uint64_t nodeIdInt = IdUtils::fromNodeId(nodeId);
            if (m_graph->getNode(nodeIdInt) != nullptr) {
                copy_buffer.rootCopiedNodeIds.insert(nodeIdInt);
                allNodeIds.insert(nodeIdInt);
            }
        } else if (kind == IdUtils::NodeIdKind::SubgraphCard) {
            const uint64_t sgId = IdUtils::fromSubgraphNodeId(nodeId);
            if (m_graph->getSubgraph(sgId) != nullptr) {
                copy_buffer.rootCopiedSubgraphIds.insert(sgId);
                allSubgraphIds.insert(sgId);
                for (uint64_t descSg : m_graph->collectSubgraphDescendantSubgraphs(sgId)) {
                    allSubgraphIds.insert(descSg);
                }
                for (uint64_t descNode : m_graph->collectSubgraphDescendantNodes(sgId)) {
                    allNodeIds.insert(descNode);
                }
            }
        }
    }

    if (allNodeIds.empty() && allSubgraphIds.empty()) {
        return;
    }

    for (uint64_t sgId : allSubgraphIds) {
        const Subgraph* sg = m_graph->getSubgraph(sgId);
        if (!sg) continue;
        Subgraph copiedSg = *sg;
        if (!copiedSg.position.isFinite() ||
            std::abs(copiedSg.position.x) >= kMaxCanvasCoord ||
            std::abs(copiedSg.position.y) >= kMaxCanvasCoord) {
            copiedSg.position = Vec2{0.0f, 0.0f};
        }
        copy_buffer.subgraphs[sgId] = std::move(copiedSg);
    }

    for (uint64_t nodeIdInt : allNodeIds) {
        const Node* node = m_graph->getNode(nodeIdInt);
        if (!node) continue;

        Node copiedNode = *node;
        if (!copiedNode.position.isFinite() ||
            std::abs(copiedNode.position.x) >= kMaxCanvasCoord ||
            std::abs(copiedNode.position.y) >= kMaxCanvasCoord) {
            copiedNode.position = Vec2{0.0f, 0.0f};
        }
        copy_buffer.nodes[nodeIdInt] = std::move(copiedNode);

        for (const auto &portId : node->input_ports) {
            if (const Port* port = m_graph->getPort(portId)) {
                copy_buffer.ports[portId] = *port;
                for (const auto &conn : m_graph->getConnectionsForPort(portId)) {
                    copy_buffer.connections.insert(*conn);
                }
            }
        }
        for (const auto &portId : node->output_ports) {
            if (const Port* port = m_graph->getPort(portId)) {
                copy_buffer.ports[portId] = *port;
                for (const auto &conn : m_graph->getConnectionsForPort(portId)) {
                    copy_buffer.connections.insert(*conn);
                }
            }
        }
    }

    // Collect crossing waypoints whose canvas & endpoints belong to the copied set (§6.4)
    auto endpointInCopyScope = [&](const VisualEndpointKey& ep, bool insideCopiedCanvas) -> bool {
        switch (ep.kind) {
            case VisualEndpointKind::RealPort:
                return copy_buffer.ports.count(ep.id) > 0;
            case VisualEndpointKind::SubgraphProxyPin:
                return copy_buffer.subgraphs.count(ep.id) > 0;
            case VisualEndpointKind::BoundaryPortal:
                return insideCopiedCanvas || copy_buffer.ports.count(ep.id) > 0;
        }
        return false;
    };

    for (const auto& [key, data] : m_graph->getAllCrossingWaypoints()) {
        if (data.waypoints.empty()) continue;
        const bool insideCopiedCanvas = (copy_buffer.subgraphs.count(key.canvas_subgraph_id) > 0);
        const bool onActiveCanvas = (key.canvas_subgraph_id == m_activeSubgraphId);
        if (!insideCopiedCanvas && !onActiveCanvas) continue;
        if (endpointInCopyScope(key.from, insideCopiedCanvas) &&
            endpointInCopyScope(key.to, insideCopiedCanvas)) {
            copy_buffer.crossingWaypoints.emplace_back(key, data);
        }
    }

    VLOG(1) << "Copied " << copy_buffer.nodes.size() << " nodes, "
            << copy_buffer.subgraphs.size() << " subgraphs to clipboard. At " << m_editorName;
}

void FactoryNodeEditor::cut(CopyBuffer &copyBuffer) {
    copy(copyBuffer);

    if (copyBuffer.isEmpty()) return;

    auto cmd = std::make_unique<CompositeCommand>("Cut Selection");

    std::vector<uint64_t> rootNodes(copyBuffer.rootCopiedNodeIds.begin(), copyBuffer.rootCopiedNodeIds.end());
    std::sort(rootNodes.begin(), rootNodes.end());
    for (uint64_t nodeId : rootNodes) {
        cmd->addCommand(std::make_unique<RemoveNodeCommand>(nodeId));
    }

    std::vector<uint64_t> rootSgs(copyBuffer.rootCopiedSubgraphIds.begin(), copyBuffer.rootCopiedSubgraphIds.end());
    std::sort(rootSgs.begin(), rootSgs.end());
    for (uint64_t sgId : rootSgs) {
        cmd->addCommand(std::make_unique<DeleteSubgraphCommand>(sgId));
    }

    if (!cmd->isEmpty()) {
        executeCommand(std::move(cmd));
    }
    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(m_context);
    ed::ClearSelection();
    syncSelectionCache();
    ed::SetCurrentEditor(prevCtx);
    VLOG(1) << "Cut " << copyBuffer.nodes.size() << " nodes, "
            << copyBuffer.subgraphs.size() << " subgraphs to clipboard. At " << m_editorName;
}

void FactoryNodeEditor::paste(const CopyBuffer &copy_buffer, bool mapExternalConnections) {
    if (copy_buffer.isEmpty()) return;

    const bool gameIdMismatch = !copy_buffer.gameId.empty() &&
                                !m_graph->getGameData().game.id.empty() &&
                                copy_buffer.gameId != m_graph->getGameData().game.id;
    const bool gameNameMismatch = copy_buffer.gameId.empty() &&
                                  copy_buffer.gameName != m_graph->getGameData().game.name;
    if (gameIdMismatch || gameNameMismatch) {
        NotificationManager::instance().addToast(
            "Paste Failed",
            "Cannot paste: Game mismatch ('" + copy_buffer.gameName + "' vs '" + m_graph->getGameData().game.name + "')",
            NotificationType::Warning
        );
        return;
    }

    if (copy_buffer.sourceEditor != this) {
        mapExternalConnections = false;
    }

    CopyBuffer filteredBuffer;
    filteredBuffer.gameId = copy_buffer.gameId;
    filteredBuffer.gameName = copy_buffer.gameName;
    filteredBuffer.sourceEditor = copy_buffer.sourceEditor;
    filteredBuffer.subgraphs = copy_buffer.subgraphs;
    filteredBuffer.rootCopiedSubgraphIds = copy_buffer.rootCopiedSubgraphIds;

    const auto& gameData = m_graph->getGameData();
    std::unordered_set<uint64_t> validNodeIds;
    int skippedNodes = 0;

    for (const auto& [id, node] : copy_buffer.nodes) {
        if (node.isVirtualTerminal()) {
            const std::string resolvedRes = gameData.resolveResourceId(node.virtual_resource_key);
            if (!resolvedRes.empty() && gameData.findResource(resolvedRes) != nullptr) {
                filteredBuffer.nodes[id] = node;
                filteredBuffer.nodes[id].virtual_resource_key = resolvedRes;
                if (!filteredBuffer.nodes[id].position.isFinite()) {
                    filteredBuffer.nodes[id].position = Vec2{0.0f, 0.0f};
                }
                validNodeIds.insert(id);
                for (const auto& [pid, port] : copy_buffer.ports) {
                    if (port.node_id == id) {
                        filteredBuffer.ports[pid] = port;
                        filteredBuffer.ports[pid].resource_key = resolvedRes;
                    }
                }
            } else {
                skippedNodes++;
                VLOG(2) << "Skipping paste of virtual terminal " << node.name
                        << " (ID: " << id << ") due to missing resource '" << node.virtual_resource_key << "'.";
            }
            continue;
        }

        const Recipe* recipePtr = gameData.findRecipe(node.selected_recipe_key);

        if (recipePtr) {
            const Recipe& recipe = *recipePtr;
            bool machineValid = !node.machine_key.empty() &&
                                std::find(recipe.compatible_machine_ids.begin(),
                                          recipe.compatible_machine_ids.end(),
                                          node.machine_key) != recipe.compatible_machine_ids.end();

            filteredBuffer.nodes[id] = node;
            if (!machineValid) {
                if (!recipe.compatible_machine_ids.empty()) {
                    filteredBuffer.nodes[id].machine_key = m_graph->resolvePreferredMachine(recipe.compatible_machine_ids);
                } else {
                    filteredBuffer.nodes[id].machine_key = "";
                }
            }
            if (!filteredBuffer.nodes[id].position.isFinite()) {
                filteredBuffer.nodes[id].position = Vec2{0.0f, 0.0f};
            }
            validNodeIds.insert(id);

            for (const auto& [pid, port] : copy_buffer.ports) {
                if (port.node_id == id) {
                    filteredBuffer.ports[pid] = port;
                }
            }
        } else {
            skippedNodes++;
            VLOG(2) << "Skipping paste of node " << node.name << " (ID: " << id << ") due to missing recipe/machine.";
        }
    }

    for (uint64_t nid : copy_buffer.rootCopiedNodeIds) {
        if (validNodeIds.count(nid) > 0) {
            filteredBuffer.rootCopiedNodeIds.insert(nid);
        }
    }

    if (filteredBuffer.nodes.empty() && filteredBuffer.subgraphs.empty()) {
        if (skippedNodes > 0) {
            NotificationManager::instance().addToast("Paste Failed", "All " + std::to_string(skippedNodes) + " copied nodes contained invalid recipes/machines for this game version.", NotificationType::Warning);
        }
        return;
    }

    for (const auto& conn : copy_buffer.connections) {
        bool fromInSource = copy_buffer.ports.count(conn.from_port);
        bool toInSource = copy_buffer.ports.count(conn.to_port);

        bool fromValid = fromInSource && validNodeIds.count(copy_buffer.ports.at(conn.from_port).node_id);
        bool toValid = toInSource && validNodeIds.count(copy_buffer.ports.at(conn.to_port).node_id);

        bool fromSkipped = fromInSource && !fromValid;
        bool toSkipped = toInSource && !toValid;

        if (!fromSkipped && !toSkipped) {
            filteredBuffer.connections.insert(conn);
        }
    }

    auto endpointValid = [&](const VisualEndpointKey& ep) -> bool {
        if (ep.kind == VisualEndpointKind::RealPort) {
            return filteredBuffer.ports.count(ep.id) > 0;
        }
        if (ep.kind == VisualEndpointKind::SubgraphProxyPin) {
            return filteredBuffer.subgraphs.count(ep.id) > 0;
        }
        if (copy_buffer.ports.count(ep.id) > 0) {
            return filteredBuffer.ports.count(ep.id) > 0;
        }
        return true;
    };
    for (const auto& [key, data] : copy_buffer.crossingWaypoints) {
        if (endpointValid(key.from) && endpointValid(key.to)) {
            filteredBuffer.crossingWaypoints.emplace_back(key, data);
        }
    }

    if (skippedNodes > 0) {
        NotificationManager::instance().addToast("Partial Paste", std::to_string(skippedNodes) + " node(s) were skipped because their recipes or machines don't exist in this game data.", NotificationType::Warning);
    }

    executeCommand(std::make_unique<PasteCommand>(
        std::move(filteredBuffer), mapExternalConnections, std::nullopt, m_activeSubgraphId));
    syncSelectionCache();
    VLOG(1) << "Pasted clipboard into subgraph " << m_activeSubgraphId << ". At " << m_editorName;
}

void FactoryNodeEditor::duplicateSelection() {
    if (!m_context || !m_graph) return;
    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(m_context);

    CopyBuffer localBuf;
    copy(localBuf);
    if (localBuf.isEmpty()) {
        ed::SetCurrentEditor(prevCtx);
        return;
    }

    // Keep only internal connections between copied nodes/subgraphs
    std::unordered_set<uint64_t> selectedPortIds;
    selectedPortIds.reserve(localBuf.ports.size());
    for (const auto& [pid, _] : localBuf.ports) {
        selectedPortIds.insert(pid);
    }
    for (auto it = localBuf.connections.begin(); it != localBuf.connections.end();) {
        if (!selectedPortIds.contains(it->from_port) || !selectedPortIds.contains(it->to_port)) {
            it = localBuf.connections.erase(it);
        } else {
            ++it;
        }
    }

    Vec2 center{0.0f, 0.0f};
    size_t topCount = 0;
    for (uint64_t nid : localBuf.rootCopiedNodeIds) {
        if (auto it = localBuf.nodes.find(nid); it != localBuf.nodes.end()) {
            const Vec2 p = it->second.position.isFinite() ? it->second.position : Vec2{0.0f, 0.0f};
            center.x += p.x;
            center.y += p.y;
            ++topCount;
        }
    }
    for (uint64_t sgId : localBuf.rootCopiedSubgraphIds) {
        if (auto it = localBuf.subgraphs.find(sgId); it != localBuf.subgraphs.end()) {
            const Vec2 p = it->second.position.isFinite() ? it->second.position : Vec2{0.0f, 0.0f};
            center.x += p.x;
            center.y += p.y;
            ++topCount;
        }
    }
    if (topCount > 0) {
        const float invCount = 1.0f / static_cast<float>(topCount);
        center.x *= invCount;
        center.y *= invCount;
    }

    constexpr float kDuplicateOffset = 32.0f;
    executeCommand(std::make_unique<PasteCommand>(
        std::move(localBuf), /*mapExternalConnections=*/false,
        Vec2{center.x + kDuplicateOffset, center.y + kDuplicateOffset},
        m_activeSubgraphId));
    syncSelectionCache();
    ed::SetCurrentEditor(prevCtx);
    VLOG(1) << "Duplicated selection (+32, +32) in editor: " << m_editorName;
}


void FactoryNodeEditor::toggleMuteSelectedNodes() {
    if (!m_context || !m_graph) return;
    commitPendingEdits();
    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(m_context);
    std::vector<ed::NodeId> selectedNodes;
    selectedNodes.resize(static_cast<size_t>(std::max(0, ed::GetSelectedObjectCount())));
    int nodeCount = ed::GetSelectedNodes(selectedNodes.data(), static_cast<int>(selectedNodes.size()));
    selectedNodes.resize(static_cast<size_t>(std::max(0, nodeCount)));
    ed::SetCurrentEditor(prevCtx);
    if (selectedNodes.empty()) return;

    std::vector<uint64_t> validNodeIds;
    std::vector<uint64_t> validSubgraphIds;
    validNodeIds.reserve(selectedNodes.size());
    bool anyUnmuted = false;
    for (ed::NodeId nid : selectedNodes) {
        const auto kind = IdUtils::classifyNodeId(nid);
        if (kind == IdUtils::NodeIdKind::RealNode) {
            const uint64_t id = IdUtils::fromNodeId(nid);
            if (const Node* n = m_graph->getNode(id)) {
                validNodeIds.push_back(id);
                if (!n->muted) {
                    anyUnmuted = true;
                }
            }
        } else if (kind == IdUtils::NodeIdKind::SubgraphCard) {
            const uint64_t sgId = IdUtils::fromSubgraphNodeId(nid);
            if (const Subgraph* sg = m_graph->getSubgraph(sgId)) {
                validSubgraphIds.push_back(sgId);
                if (!sg->muted) {
                    anyUnmuted = true;
                }
            }
        }
    }
    if (validNodeIds.empty() && validSubgraphIds.empty()) return;

    const bool targetMuted = anyUnmuted;
    const size_t totalItems = validNodeIds.size() + validSubgraphIds.size();
    if (totalItems == 1) {
        if (validNodeIds.size() == 1) {
            if (const Node* n = m_graph->getNode(validNodeIds[0]); n && n->muted != targetMuted) {
                executeCommand(std::make_unique<ToggleNodeMutedCommand>(validNodeIds[0], n->muted, targetMuted));
            }
        } else {
            if (const Subgraph* sg = m_graph->getSubgraph(validSubgraphIds[0]); sg && sg->muted != targetMuted) {
                executeCommand(std::make_unique<ToggleSubgraphMutedCommand>(validSubgraphIds[0], sg->muted, targetMuted));
            }
        }
        return;
    }

    auto cmd = std::make_unique<CompositeCommand>(
        targetMuted ? "Mute Selection" : "Unmute Selection", CommandFlags{true, false});
    for (uint64_t id : validNodeIds) {
        if (const Node* n = m_graph->getNode(id); n && n->muted != targetMuted) {
            cmd->addCommand(std::make_unique<ToggleNodeMutedCommand>(id, n->muted, targetMuted));
        }
    }
    for (uint64_t sgId : validSubgraphIds) {
        if (const Subgraph* sg = m_graph->getSubgraph(sgId); sg && sg->muted != targetMuted) {
            cmd->addCommand(std::make_unique<ToggleSubgraphMutedCommand>(sgId, sg->muted, targetMuted));
        }
    }
    if (!cmd->isEmpty()) {
        executeCommand(std::move(cmd));
    }
}

uint64_t FactoryNodeEditor::groupSelectedIntoSubgraph() {
    if (!m_context || !m_graph) return kRootSubgraphId;
    commitPendingEdits();
    syncSelectionCache();

    std::vector<uint64_t> nodesToGroup;
    for (uint64_t nid : m_selectedNodeIds) {
        if (const Node* n = m_graph->getNode(nid); n && n->subgraph_id == m_activeSubgraphId) {
            nodesToGroup.push_back(nid);
        }
    }
    std::vector<uint64_t> subgraphsToGroup;
    for (uint64_t sgId : m_selectedSubgraphIds) {
        if (const Subgraph* sg = m_graph->getSubgraph(sgId); sg && sg->parent_id == m_activeSubgraphId) {
            subgraphsToGroup.push_back(sgId);
        }
    }
    if (nodesToGroup.empty() && subgraphsToGroup.empty()) {
        return kRootSubgraphId;
    }

    auto cmd = std::make_unique<GroupSubgraphCommand>(
        m_activeSubgraphId, std::move(nodesToGroup), std::move(subgraphsToGroup));
    GroupSubgraphCommand* rawCmd = cmd.get();
    executeCommand(std::move(cmd));

    const uint64_t createdSgId = rawCmd->getCreatedSubgraphId();
    if (createdSgId != kRootSubgraphId) {
        selectCanvasItems({}, {createdSgId}, /*append=*/false);
    }
    return createdSgId;
}

bool FactoryNodeEditor::ungroupSelectedSubgraphs() {
    if (!m_context || !m_graph) return false;
    commitPendingEdits();
    syncSelectionCache();

    std::vector<uint64_t> subgraphsToUngroup;
    for (uint64_t sgId : m_selectedSubgraphIds) {
        if (const Subgraph* sg = m_graph->getSubgraph(sgId); sg && sg->parent_id == m_activeSubgraphId) {
            subgraphsToUngroup.push_back(sgId);
        }
    }
    if (subgraphsToUngroup.empty()) {
        return false;
    }

    std::vector<uint64_t> ungroupedNodes;
    std::vector<uint64_t> ungroupedSubgraphs;

    if (subgraphsToUngroup.size() == 1) {
        auto cmd = std::make_unique<UngroupSubgraphCommand>(subgraphsToUngroup[0]);
        UngroupSubgraphCommand* rawCmd = cmd.get();
        executeCommand(std::move(cmd));
        ungroupedNodes = rawCmd->getUngroupedNodeIds();
        ungroupedSubgraphs = rawCmd->getUngroupedSubgraphIds();
    } else {
        auto composite = std::make_unique<CompositeCommand>(
            "Ungroup " + std::to_string(subgraphsToUngroup.size()) + " Subgraphs",
            CommandFlags{false, true});
        std::vector<UngroupSubgraphCommand*> rawCmds;
        rawCmds.reserve(subgraphsToUngroup.size());
        for (uint64_t sgId : subgraphsToUngroup) {
            auto subCmd = std::make_unique<UngroupSubgraphCommand>(sgId);
            rawCmds.push_back(subCmd.get());
            composite->addCommand(std::move(subCmd));
        }
        executeCommand(std::move(composite));
        for (UngroupSubgraphCommand* rawCmd : rawCmds) {
            const auto& ns = rawCmd->getUngroupedNodeIds();
            const auto& sgs = rawCmd->getUngroupedSubgraphIds();
            ungroupedNodes.insert(ungroupedNodes.end(), ns.begin(), ns.end());
            ungroupedSubgraphs.insert(ungroupedSubgraphs.end(), sgs.begin(), sgs.end());
        }
    }

    selectCanvasItems(ungroupedNodes, ungroupedSubgraphs, /*append=*/false);
    return true;
}

uint64_t FactoryNodeEditor::createEmptySubgraphAt(const Vec2& canvasPos) {
    if (!m_graph) return kRootSubgraphId;
    commitPendingEdits();
    const std::string name = proposeSubgraphName(*m_graph, m_activeSubgraphId, {}, {});
    auto cmd = std::make_unique<CreateSubgraphCommand>(name, m_activeSubgraphId, canvasPos);
    CreateSubgraphCommand* rawCmd = cmd.get();
    executeCommand(std::move(cmd));
    const uint64_t createdSgId = rawCmd->getCreatedSubgraphId();
    if (createdSgId != kRootSubgraphId) {
        selectCanvasItems({}, {createdSgId}, /*append=*/false);
    }
    return createdSgId;
}

uint64_t FactoryNodeEditor::createEmptySubgraphAtViewportCenter() {
    Vec2 centerCanvas{0.0f, 0.0f};
    if (m_context) {
        ed::EditorContext* prevCtx = ed::GetCurrentEditor();
        ed::SetCurrentEditor(m_context);
        const ImVec2 screenCenter(m_windowPos.x + m_windowSize.x * 0.5f,
                                  m_windowPos.y + m_windowSize.y * 0.5f);
        const ImVec2 c = ed::ScreenToCanvas(screenCenter);
        if (std::isfinite(c.x) && std::isfinite(c.y)) {
            centerCanvas = Vec2{c.x, c.y};
        }
        ed::SetCurrentEditor(prevCtx);
    }
    return createEmptySubgraphAt(centerCanvas);
}

bool FactoryNodeEditor::moveSelectionToSubgraph(uint64_t targetSubgraphId) {
    if (!m_context || !m_graph) return false;
    syncSelectionCache();
    return moveItemsToSubgraph(targetSubgraphId, m_selectedNodeIds, m_selectedSubgraphIds);
}

bool FactoryNodeEditor::promoteSubgraphStubTerminalsToParent(uint64_t subgraphId) {
    if (!m_graph) return false;
    const Subgraph* sg = m_graph->getSubgraph(subgraphId);
    if (!sg) return false;

    const SubgraphCanvasView parentView = buildSubgraphCanvasView(*m_graph, m_solver.get(), sg->parent_id);
    const SubgraphCardView* card = nullptr;
    for (const SubgraphCardView& c : parentView.subgraph_cards) {
        if (c.subgraph_id == subgraphId) {
            card = &c;
            break;
        }
    }
    if (!card) return false;

    std::vector<uint64_t> sourceIds;
    std::vector<uint64_t> sinkIds;
    std::unordered_set<uint64_t> seen;
    for (const ProxyPinView& pin : card->input_pins) {
        for (uint64_t nid : pin.stub_terminal_ids) {
            if (seen.insert(nid).second) sourceIds.push_back(nid);
        }
    }
    for (const ProxyPinView& pin : card->output_pins) {
        for (uint64_t nid : pin.stub_terminal_ids) {
            if (seen.insert(nid).second) sinkIds.push_back(nid);
        }
    }
    if (sourceIds.empty() && sinkIds.empty()) {
        return false;
    }

    const NodeDensity density = SettingsManager::instance().getSettings().nodeDensity;
    const NodeLayout cardLayout = computeSubgraphCardLayout(*card, density);
    const Vec2 cardPos = sg->position.isFinite() ? sg->position : Vec2{0.0f, 0.0f};
    const float cardMidY = cardPos.y + cardLayout.size.y * 0.5f;
    constexpr float kStrideY = NodeLayoutMetrics::kTerminalHeight + 10.0f;
    constexpr float kMarginX = 180.0f;

    auto cmd = std::make_unique<CompositeCommand>("Promote Terminals to Parent", CommandFlags{true, true});

    auto enqueueSide = [&](const std::vector<uint64_t>& ids, bool isLeft) {
        const float totalH = ids.empty() ? 0.0f : (static_cast<float>(ids.size() - 1) * kStrideY + NodeLayoutMetrics::kTerminalHeight);
        const float startY = cardMidY - totalH * 0.5f;
        for (size_t i = 0; i < ids.size(); ++i) {
            const Node* n = m_graph->getNode(ids[i]);
            if (!n) continue;
            const float x = isLeft
                ? (cardPos.x - kMarginX - NodeLayoutMetrics::kTerminalWidthDefault)
                : (cardPos.x + cardLayout.size.x + kMarginX);
            const float y = startY + static_cast<float>(i) * kStrideY;
            const Vec2 curPos = n->position.isFinite() ? n->position : Vec2{0.0f, 0.0f};
            cmd->addCommand(std::make_unique<SetSubgraphMembershipCommand>(
                sg->parent_id, std::vector<uint64_t>{n->id}, std::vector<uint64_t>{},
                Vec2{x - curPos.x, y - curPos.y}));
        }
    };
    enqueueSide(sourceIds, /*isLeft=*/true);
    enqueueSide(sinkIds, /*isLeft=*/false);

    if (cmd->isEmpty()) return false;
    commitPendingEdits();
    executeCommand(std::move(cmd));
    return true;
}

bool FactoryNodeEditor::unplugSubgraphStubTerminals(uint64_t subgraphId) {
    if (!m_graph) return false;
    const Subgraph* sg = m_graph->getSubgraph(subgraphId);
    if (!sg) return false;

    const SubgraphCanvasView parentView = buildSubgraphCanvasView(*m_graph, m_solver.get(), sg->parent_id);
    const SubgraphCardView* card = nullptr;
    for (const SubgraphCardView& c : parentView.subgraph_cards) {
        if (c.subgraph_id == subgraphId) {
            card = &c;
            break;
        }
    }
    if (!card) return false;

    std::vector<uint64_t> stubIds;
    std::unordered_set<uint64_t> seen;
    for (const ProxyPinView& pin : card->input_pins) {
        for (uint64_t nid : pin.stub_terminal_ids) {
            if (seen.insert(nid).second) stubIds.push_back(nid);
        }
    }
    for (const ProxyPinView& pin : card->output_pins) {
        for (uint64_t nid : pin.stub_terminal_ids) {
            if (seen.insert(nid).second) stubIds.push_back(nid);
        }
    }
    if (stubIds.empty()) return false;
    std::sort(stubIds.begin(), stubIds.end());

    commitPendingEdits();
    auto cmd = std::make_unique<CompositeCommand>(
        "Unplug Internal Terminals (" + std::to_string(stubIds.size()) + ")",
        CommandFlags{true, true});
    for (uint64_t nid : stubIds) {
        cmd->addCommand(std::make_unique<RemoveNodeCommand>(nid));
    }
    executeCommand(std::move(cmd));
    return true;
}

bool FactoryNodeEditor::detachPortalToVirtualTerminal(uint64_t peerPortId) {
    if (!m_graph || m_activeSubgraphId == kRootSubgraphId) return false;
    ensureCanvasViewFresh();
    const BoundaryPortalView* portal = findCachedPortalView(peerPortId);
    if (!portal || portal->connection_ids.empty()) return false;

    commitPendingEdits();
    const Vec2 spawnPos = portal->position.isFinite() ? portal->position : Vec2{0.0f, 0.0f};
    auto cmd = std::make_unique<DetachPortalToVirtualTerminalCommand>(
        m_activeSubgraphId, peerPortId, spawnPos);
    const auto* rawCmd = cmd.get();
    executeCommand(std::move(cmd));
    const uint64_t newTermId = rawCmd->getCreatedTerminalNodeId();
    if (newTermId != static_cast<uint64_t>(-1)) {
        selectCanvasItems({newTermId}, {}, /*append=*/false);
        return true;
    }
    return false;
}

bool FactoryNodeEditor::moveItemsToSubgraph(
    uint64_t targetSubgraphId,
    const std::vector<uint64_t>& nodeIds,
    const std::vector<uint64_t>& subgraphIds) {
    if (!m_graph) return false;
    if (targetSubgraphId != kRootSubgraphId && m_graph->getSubgraph(targetSubgraphId) == nullptr) {
        return false;
    }
    commitPendingEdits();

    std::vector<uint64_t> validNodes;
    for (uint64_t nid : nodeIds) {
        if (const Node* n = m_graph->getNode(nid); n && n->subgraph_id != targetSubgraphId) {
            validNodes.push_back(nid);
        }
    }
    std::vector<uint64_t> validSgs;
    for (uint64_t sgId : subgraphIds) {
        const Subgraph* sg = m_graph->getSubgraph(sgId);
        if (!sg || sg->parent_id == targetSubgraphId) continue;
        if (sgId == targetSubgraphId || m_graph->isSubgraphDescendantOf(targetSubgraphId, sgId)) {
            continue; // Prevent hierarchy cycle
        }
        validSgs.push_back(sgId);
    }
    if (validNodes.empty() && validSgs.empty()) {
        return false;
    }

    auto cmd = std::make_unique<SetSubgraphMembershipCommand>(
        targetSubgraphId, std::move(validNodes), std::move(validSgs));
    SetSubgraphMembershipCommand* rawCmd = cmd.get();
    executeCommand(std::move(cmd));
    if (rawCmd->didMoveAnything() && m_context) {
        ed::EditorContext* prevCtx = ed::GetCurrentEditor();
        ed::SetCurrentEditor(m_context);
        ed::ClearSelection();
        syncSelectionCache();
        ed::SetCurrentEditor(prevCtx);
        return true;
    }
    return false;
}

void FactoryNodeEditor::openMachineConstraintPopover(uint64_t nodeId, const ImVec2& anchorScreenPos) {
    commitActiveMachineConstraintEdit();
    m_machineConstraintNodeId = nodeId;
    m_machineConstraintPopoverPos = anchorScreenPos;
    m_openMachineConstraintPopover = true;
    m_isMachineConstraintPopoverInitialized = false;
}

void FactoryNodeEditor::openPinConstraintPopover(uint64_t portId, const ImVec2& screenPos) {
    commitActivePinConstraintEdit();
    m_openPinContextMenuDeferred = true;
    m_deferredPinContextPortId = portId;
    m_deferredPinContextPos = screenPos;
}

void FactoryNodeEditor::createConnectedVirtualTerminal(uint64_t fromPortId, const Vec2& canvasPos) {
    if (!m_graph) return;
    const Port* srcPort = m_graph->getPort(fromPortId);
    if (!srcPort || srcPort->resource_key.empty()) return;

    const bool srcIsInput = m_graph->isInputPort(fromPortId);
    const NodeKind kind = srcIsInput ? NodeKind::ResourceSource : NodeKind::ResourceSink;
    createConnectedVirtualTerminalForPorts(kind, srcPort->resource_key, {fromPortId}, canvasPos,
                                           /*openRatePopover=*/false);
}

void FactoryNodeEditor::createConnectedVirtualTerminalForPorts(
    NodeKind kind,
    const std::string& resourceKey,
    const std::vector<uint64_t>& targetPortIds,
    const Vec2& canvasPos,
    bool openRatePopover) {
    if (!m_graph || resourceKey.empty()) return;

    const NodeDensity density = SettingsManager::instance().getSettings().nodeDensity;
    const float cardW = (density == NodeDensity::Minimal)
        ? NodeLayoutMetrics::kTerminalWidthCompact
        : NodeLayoutMetrics::kTerminalWidthDefault;
    const float cardH = NodeLayoutMetrics::kTerminalHeight;

    // Position so the terminal's single socket sits at `canvasPos` (right edge for Source, left edge for Sink).
    Vec2 nodePos = canvasPos;
    nodePos.y -= cardH * 0.5f;
    if (kind == NodeKind::ResourceSource) {
        nodePos.x -= cardW;
    }

    const uint64_t primaryPort = targetPortIds.empty() ? static_cast<uint64_t>(-1) : targetPortIds.front();
    std::vector<uint64_t> extraPorts;
    if (targetPortIds.size() > 1) {
        extraPorts.assign(targetPortIds.begin() + 1, targetPortIds.end());
    }

    auto cmd = std::make_unique<AddVirtualNodeCommand>(
        kind, resourceKey, primaryPort, nodePos, std::string{}, m_activeSubgraphId, std::move(extraPorts));
    AddVirtualNodeCommand* rawCmd = cmd.get();
    executeCommand(std::move(cmd));

    const uint64_t createdNodeId = rawCmd->getCreatedNodeId();
    const uint64_t createdPortId = rawCmd->getCreatedPortId();
    if (createdNodeId != static_cast<uint64_t>(-1)) {
        selectNodes({createdNodeId}, /*append=*/false);
    }
    if (openRatePopover && createdPortId != static_cast<uint64_t>(-1)) {
        openPinConstraintPopover(createdPortId, ImGui::GetMousePos());
    }
}

std::optional<uint64_t> FactoryNodeEditor::hitTestSubgraphCardAtCanvasPos(const ImVec2& canvasPos) const {
    if (!m_graph) return std::nullopt;
    ensureCanvasViewFresh();
    const NodeDensity density = SettingsManager::instance().getSettings().nodeDensity;
    std::optional<uint64_t> hitId;
    for (const SubgraphCardView& card : m_cachedCanvasView.subgraph_cards) {
        const Subgraph* sg = m_graph->getSubgraph(card.subgraph_id);
        if (!sg) continue;
        const NodeLayout layout = computeSubgraphCardLayout(card, density);
        const float minX = sg->position.x;
        const float minY = sg->position.y;
        const float maxX = minX + layout.size.x;
        const float maxY = minY + layout.size.y;
        if (canvasPos.x >= minX && canvasPos.x <= maxX &&
            canvasPos.y >= minY && canvasPos.y <= maxY) {
            hitId = sg->id;
        }
    }
    return hitId;
}

bool FactoryNodeEditor::hitTestNonSubgraphCardAtCanvasPos(const ImVec2& canvasPos) const {
    if (!m_graph) return false;
    ensureCanvasViewFresh();
    const NodeDensity density = SettingsManager::instance().getSettings().nodeDensity;
    for (uint64_t nid : m_cachedCanvasView.direct_node_ids) {
        const Node* n = m_graph->getNode(nid);
        if (!n) continue;
        const ImVec2 sz = resolveNodeSizeForBounds(*n, *m_graph);
        if (canvasPos.x >= n->position.x && canvasPos.x <= n->position.x + sz.x &&
            canvasPos.y >= n->position.y && canvasPos.y <= n->position.y + sz.y) {
            return true;
        }
    }
    for (const BoundaryPortalView& portal : m_cachedCanvasView.portals) {
        const NodeLayout layout = computePortalCardLayout(portal, density);
        if (canvasPos.x >= portal.position.x && canvasPos.x <= portal.position.x + layout.size.x &&
            canvasPos.y >= portal.position.y && canvasPos.y <= portal.position.y + layout.size.y) {
            return true;
        }
    }
    return false;
}

std::unique_ptr<Command> FactoryNodeEditor::buildDeleteVisualLinkCommand(
    const CrossingWaypointKey& key,
    const VisualLinkView& vl) const {
    if (!m_graph) return nullptr;
    const CrossingWaypointData* wpData = m_graph->getCrossingWaypoints(key);

    std::vector<std::pair<uint64_t, uint64_t>> connsToRemove;
    connsToRemove.reserve(vl.connection_ids.size());
    for (uint64_t cid : vl.connection_ids) {
        if (const Connection* c = m_graph->getConnection(cid)) {
            connsToRemove.emplace_back(c->from_port, c->to_port);
        }
    }
    if (connsToRemove.empty() && !wpData) {
        return nullptr;
    }
    if (connsToRemove.size() == 1 && !wpData) {
        return std::make_unique<RemoveConnectionCommand>(connsToRemove[0].first, connsToRemove[0].second);
    }

    const std::string desc = (connsToRemove.size() > 1)
        ? ("Disconnect " + std::to_string(connsToRemove.size()) + " crossing wires")
        : "Disconnect crossing wire";
    auto cmd = std::make_unique<CompositeCommand>(desc, CommandFlags{true, false});
    for (const auto& [fromP, toP] : connsToRemove) {
        cmd->addCommand(std::make_unique<RemoveConnectionCommand>(fromP, toP));
    }
    if (wpData) {
        cmd->addCommand(std::make_unique<SetCrossingWaypointsCommand>(key, *wpData, std::nullopt));
    }
    return cmd;
}

std::unique_ptr<Command> FactoryNodeEditor::buildDisconnectPortalCommand(uint64_t peerPortId) const {
    if (!m_graph || m_activeSubgraphId == kRootSubgraphId) return nullptr;
    ensureCanvasViewFresh();
    const BoundaryPortalView* portal = findCachedPortalView(peerPortId);
    if (!portal) return nullptr;

    auto cmd = std::make_unique<CompositeCommand>(
        "Disconnect Portal: " + portal->peer_label, CommandFlags{true, true});
    for (uint64_t cid : portal->connection_ids) {
        if (const Connection* c = m_graph->getConnection(cid)) {
            cmd->addCommand(std::make_unique<RemoveConnectionCommand>(c->from_port, c->to_port));
        }
    }
    if (const Subgraph* activeSg = m_graph->getSubgraph(m_activeSubgraphId)) {
        auto posIt = activeSg->portal_positions.find(peerPortId);
        if (posIt != activeSg->portal_positions.end()) {
            cmd->addCommand(std::make_unique<MovePortalCommand>(
                m_activeSubgraphId, peerPortId, posIt->second, std::optional<Vec2>(std::nullopt)));
        }
    }
    for (const VisualLinkView& vl : m_cachedCanvasView.visual_links) {
        const bool touchesPortal =
            (vl.key.from.kind == VisualEndpointKind::BoundaryPortal && vl.key.from.id == peerPortId) ||
            (vl.key.to.kind == VisualEndpointKind::BoundaryPortal && vl.key.to.id == peerPortId);
        if (!touchesPortal) continue;
        if (const CrossingWaypointData* wpData = m_graph->getCrossingWaypoints(vl.key)) {
            cmd->addCommand(std::make_unique<SetCrossingWaypointsCommand>(vl.key, *wpData, std::nullopt));
        }
    }
    if (cmd->isEmpty()) return nullptr;
    return cmd;
}

void FactoryNodeEditor::openSubgraphPortChooser(const SubgraphPortChooserState& state) {
    m_portChooser = state;
    m_portChooser.shouldOpen = true;
    m_portChooser.searchBuf[0] = '\0';
    m_portChooser.highlightRow = 0;
    m_portChooser.focusSearchNextFrame = true;
}


void FactoryNodeEditor::requestFocusSubgraphNameInput() {
    m_focusSubgraphNameInputNextFrame = true;
}

void FactoryNodeEditor::openRenameSubgraphPopup(uint64_t subgraphId) {
    if (!m_graph) return;
    const Subgraph* sg = m_graph->getSubgraph(subgraphId);
    if (!sg) return;
    m_renameSubgraphPopupId = subgraphId;
    std::snprintf(m_renameSubgraphPopupBuf, sizeof(m_renameSubgraphPopupBuf), "%s", sg->name.c_str());
    m_openRenameSubgraphPopupDeferred = true;
    m_renameSubgraphPopupFocusNext = true;
}

bool FactoryNodeEditor::autoArrange(bool wholeCanvasOnly) {
    if (!m_graph) return false;
    commitPendingEdits();

    if (m_context) {
        ed::EditorContext* prevCtx = ed::GetCurrentEditor();
        ed::SetCurrentEditor(m_context);
        syncSelectionCache();
        ed::SetCurrentEditor(prevCtx);
    }
    ensureCanvasViewFresh();

    const AppSettings& settings = SettingsManager::instance().getSettings();
    AutoLayoutOptions opts;
    opts.density = settings.nodeDensity;
    opts.link_style = settings.linkStyle;
    opts.snap_to_grid = settings.snapToGrid;
    opts.grid_snap_size = settings.gridSnapSize;
    applyAutoLayoutSpacingPreset(opts, settings.autoLayoutSpacing);
    opts.preserve_centroid = true;

    std::vector<LayoutItemKey> selectedItems;
    if (!wholeCanvasOnly) {
        selectedItems.reserve(m_selectedNodeIds.size() + m_selectedSubgraphIds.size() + m_selectedPortalIds.size());
        for (uint64_t nid : m_selectedNodeIds) {
            selectedItems.push_back(LayoutItemKey{LayoutItemKind::RealNode, nid});
        }
        for (uint64_t sgId : m_selectedSubgraphIds) {
            selectedItems.push_back(LayoutItemKey{LayoutItemKind::SubgraphCard, sgId});
        }
        for (uint64_t pid : m_selectedPortalIds) {
            selectedItems.push_back(LayoutItemKey{LayoutItemKind::BoundaryPortal, pid});
        }
        // Selection Auto-Arrange (Ctrl+L) requires at least 2 selected items so 0/1 selection never scrambles the canvas.
        if (selectedItems.size() < 2) {
            return false;
        }
    }

    const AutoLayoutResult layout = computeCanvasAutoLayout(
        *m_graph, m_solver.get(), m_activeSubgraphId, selectedItems, opts);

    auto vecNear = [](Vec2 a, Vec2 b) -> bool {
        return std::abs(a.x - b.x) <= 1e-3f && std::abs(a.y - b.y) <= 1e-3f;
    };
    auto vecListNear = [&](const std::vector<Vec2>& a, const std::vector<Vec2>& b) -> bool {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); ++i) {
            if (!vecNear(a[i], b[i])) return false;
        }
        return true;
    };

    const bool isSelectionArrange = !wholeCanvasOnly && selectedItems.size() >= 2;
    auto cmd = std::make_unique<CompositeCommand>(
        isSelectionArrange ? "Auto-Arrange Selection" : "Auto-Arrange Layout",
        CommandFlags{/*needsSolve=*/false, /*needsRebuild=*/true});

    const Subgraph* activeSg = (m_activeSubgraphId != kRootSubgraphId)
        ? m_graph->getSubgraph(m_activeSubgraphId)
        : nullptr;

    for (const auto& [key, newPos] : layout.item_positions) {
        if (!newPos.isFinite()) continue;
        switch (key.kind) {
            case LayoutItemKind::RealNode: {
                if (const Node* n = m_graph->getNode(key.id)) {
                    const Vec2 oldPos = n->position.isFinite() ? n->position : Vec2{0.0f, 0.0f};
                    if (!vecNear(oldPos, newPos)) {
                        cmd->addCommand(std::make_unique<MoveNodeCommand>(key.id, oldPos, newPos));
                    }
                }
                break;
            }
            case LayoutItemKind::SubgraphCard: {
                if (const Subgraph* sg = m_graph->getSubgraph(key.id)) {
                    const Vec2 oldPos = sg->position.isFinite() ? sg->position : Vec2{0.0f, 0.0f};
                    if (!vecNear(oldPos, newPos)) {
                        cmd->addCommand(std::make_unique<MoveSubgraphCommand>(key.id, oldPos, newPos));
                    }
                }
                break;
            }
            case LayoutItemKind::BoundaryPortal: {
                if (activeSg) {
                    std::optional<Vec2> oldSaved;
                    if (auto it = activeSg->portal_positions.find(key.id); it != activeSg->portal_positions.end()) {
                        oldSaved = it->second;
                    }
                    const BoundaryPortalView* pv = findCachedPortalView(key.id);
                    const Vec2 curEffective = pv ? pv->position : (oldSaved.value_or(Vec2{0.0f, 0.0f}));
                    if (!oldSaved.has_value() || !vecNear(curEffective, newPos)) {
                        cmd->addCommand(std::make_unique<MovePortalCommand>(
                            m_activeSubgraphId, key.id, oldSaved, newPos));
                    }
                }
                break;
            }
        }
    }

    for (const auto& [edgeKey, newWaypoints] : layout.edge_waypoints) {
        if (!edgeKey.is_crossing) {
            if (const Connection* conn = m_graph->getConnection(edgeKey.connection_id)) {
                const bool wpSame = vecListNear(conn->waypoints, newWaypoints);
                const bool labelSame = !conn->label_waypoint_index.has_value();
                if (!wpSame || !labelSame) {
                    cmd->addCommand(std::make_unique<SetConnectionWaypointsCommand>(
                        conn->id,
                        conn->waypoints,
                        conn->label_waypoint_index,
                        newWaypoints,
                        std::nullopt));
                }
            }
        } else {
            const CrossingWaypointData* existing = m_graph->getCrossingWaypoints(edgeKey.crossing_key);
            std::optional<CrossingWaypointData> oldData;
            if (existing) {
                oldData = *existing;
            }
            std::optional<CrossingWaypointData> newData;
            if (!newWaypoints.empty()) {
                CrossingWaypointData d;
                d.waypoints = newWaypoints;
                d.label_waypoint_index = std::nullopt;
                newData = std::move(d);
            }
            const bool same =
                (!oldData.has_value() && !newData.has_value()) ||
                (oldData.has_value() && newData.has_value() &&
                 vecListNear(oldData->waypoints, newData->waypoints) &&
                 oldData->label_waypoint_index == newData->label_waypoint_index);
            if (!same) {
                cmd->addCommand(std::make_unique<SetCrossingWaypointsCommand>(
                    edgeKey.crossing_key, std::move(oldData), std::move(newData)));
            }
        }
    }

    if (cmd->isEmpty()) {
        return false;
    }

    executeCommand(std::move(cmd));
    m_quadtreeNeedsRebuild = true;
    m_connectionBoundsDirty = true;
    m_staggerDirty = true;
    VLOG(1) << (isSelectionArrange ? "Auto-arranged selection" : "Auto-arranged canvas")
            << " (" << layout.item_positions.size() << " items, "
            << layout.layer_count << " layers, "
            << layout.final_crossing_count << " crossings, "
            << layout.reversed_edge_count << " reversed) in editor: " << m_editorName;
    return true;
}



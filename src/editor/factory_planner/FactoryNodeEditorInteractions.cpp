#define IMGUI_DEFINE_MATH_OPERATORS
#include "FactoryNodeEditor.h"
#include "FactoryNodeEditorInternal.h"
#include "imgui.h"
#include "imgui_node_editor.h"

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <functional>
#include <string>
#include <unordered_set>
#include <utility>

#include "common/IdUtils.h"
#include "common/NumberFormat.h"
#include "common/StringUtils.h"
#include "editor/Theme.h"
#include "services/FontRegistry.h"
#include "services/IconCache.h"
#include "services/SettingsManager.h"

namespace ed = ax::NodeEditor;
using namespace factory_editor_internal;

void FactoryNodeEditor::handleUserInteractions() {
    auto showLabel = [](const char* label, ImColor color)
    {
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() - ImGui::GetTextLineHeight());
        auto size = ImGui::CalcTextSize(label);

        auto padding = ImGui::GetStyle().FramePadding;
        auto spacing = ImGui::GetStyle().ItemSpacing;

        ImGui::SetCursorPos(ImGui::GetCursorPos() + ImVec2(spacing.x, -spacing.y));

        auto rectMin = ImGui::GetCursorScreenPos() - padding;
        auto rectMax = ImGui::GetCursorScreenPos() + size + padding;

        auto drawList = ImGui::GetWindowDrawList();
        drawList->AddRectFilled(rectMin, rectMax, color, size.y * 0.15f);
        ImGui::TextUnformatted(label);
    };
    // --- Handle new links being created interactively (Subgraphs spec §5.2) ---
    auto resolveRealOrPortalPort = [&](ed::PinId pid) -> std::optional<uint64_t> {
        const auto kind = IdUtils::classifyPinId(pid);
        if (kind == IdUtils::PinIdKind::RealPin) {
            return IdUtils::fromPinId(pid);
        }
        if (kind == IdUtils::PinIdKind::PortalPin) {
            return IdUtils::fromPortalPinId(pid);
        }
        return std::nullopt;
    };

    auto findSingleReplaceableStubOnProxyPin = [&](uint64_t sgId, bool isOutput,
                                                   const std::string& resourceKey) -> std::optional<uint64_t> {
        ensureCanvasViewFresh();
        const SubgraphCardView* card = findCachedSubgraphCardView(sgId);
        if (!card) return std::nullopt;
        const auto& pins = isOutput ? card->output_pins : card->input_pins;
        for (const ProxyPinView& pin : pins) {
            if (pin.resource_key == resourceKey) {
                if (!pin.has_crossing_wires && !pin.has_unwired_ports &&
                    pin.has_stub_terminals && pin.stub_terminal_ids.size() == 1) {
                    return pin.stub_terminal_ids[0];
                }
                break;
            }
        }
        return std::nullopt;
    };

    auto handleRealToSubgraphDrop = [&](uint64_t realPortId,
                                        uint64_t targetSgId,
                                        bool showCardBodyHint) {
        const Port* realPort = m_graph->getPort(realPortId);
        const Subgraph* targetSg = m_graph->getSubgraph(targetSgId);
        if (!realPort || realPort->resource_key.empty() || !targetSg) {
            ed::RejectNewItem(ImColor(255, 128, 128), 1.0f);
            return;
        }
        const bool realIsInput = m_graph->isInputPort(realPortId);
        const bool wantInnerInput = !realIsInput;

        // Direct drop onto a single-stub proxy pin replaces that virtual terminal atomically (Option 2)
        if (!showCardBodyHint) {
            if (const auto singleStubId = findSingleReplaceableStubOnProxyPin(
                    targetSgId, /*isOutput=*/realIsInput, realPort->resource_key);
                singleStubId.has_value()) {
                const Node* stubNode = m_graph->getNode(*singleStubId);
                if (ed::AcceptNewItem(ImColor(56, 189, 248), 1.2f)) {
                    executeCommand(std::make_unique<ReplaceVirtualStubCommand>(*singleStubId, realPortId));
                } else {
                    const std::string stubName = (stubNode && !stubNode->name.empty()) ? stubNode->name : "Stub";
                    const std::string lbl = "+ Replace " + stubName;
                    showLabel(lbl.c_str(), ImColor(24, 58, 72, 210));
                }
                return;
            }
        }

        const auto candidates = collectCompatibleInnerPorts(
            *m_graph, targetSgId, realPort->resource_key, wantInnerInput, realPortId);
        if (candidates.empty()) {
            if (showCardBodyHint) {
                showLabel("No compatible ports", ImColor(72, 28, 28, 210));
            }
            ed::RejectNewItem(ImColor(255, 128, 128), 1.0f);
            return;
        }

        if (candidates.size() == 1) {
            const CompatibleInnerPort& match = candidates[0];
            if (match.is_virtual_stub) {
                if (ed::AcceptNewItem(ImColor(56, 189, 248), 1.2f)) {
                    executeCommand(std::make_unique<ReplaceVirtualStubCommand>(match.node_id, realPortId));
                } else {
                    const std::string lbl = "+ Replace " + match.node_name;
                    showLabel(lbl.c_str(), ImColor(24, 58, 72, 210));
                }
                return;
            }
            const uint64_t fromP = realIsInput ? match.port_id : realPortId;
            const uint64_t toP = realIsInput ? realPortId : match.port_id;
            const bool exists = m_graph->connectionExists(fromP, toP);
            const ImColor color = exists ? ImColor(255, 128, 128) : ImColor(128, 255, 128);
            if (ed::AcceptNewItem(color, 1.2f)) {
                if (exists) {
                    executeCommand(std::make_unique<RemoveConnectionCommand>(fromP, toP));
                } else {
                    executeCommand(std::make_unique<AddConnectionCommand>(fromP, toP));
                }
            } else if (exists) {
                showLabel("- Remove Link", ImColor(48, 32, 32, 200));
            } else {
                const std::string lbl = showCardBodyHint
                    ? (std::string(wantInnerInput ? "+ Connect into " : "+ Connect from ") + targetSg->name)
                    : ("+ Connect to " + match.node_name);
                showLabel(lbl.c_str(), ImColor(32, 45, 32, 200));
            }
            return;
        }

        const std::string lbl = showCardBodyHint
            ? (std::string(wantInnerInput ? "+ Connect into " : "+ Connect from ") + targetSg->name +
               " (" + std::to_string(candidates.size()) + ")")
            : ("+ Choose Port (" + std::to_string(candidates.size()) + ")...");
        if (ed::AcceptNewItem(ImColor(128, 255, 128), 1.2f)) {
            SubgraphPortChooserState st;
            st.mode = PortChooserMode::SingleTarget;
            st.anchorScreenPos = ImGui::GetMousePos();
            st.targetSubgraphId = targetSgId;
            st.resourceKey = realPort->resource_key;
            st.wantInput = wantInnerInput;
            st.fixedPortId = realPortId;
            st.fixedIsInput = realIsInput;
            openSubgraphPortChooser(st);
        } else {
            showLabel(lbl.c_str(), ImColor(32, 45, 32, 200));
        }
    };

    auto handleSubgraphToSubgraphDrop = [&](uint64_t outSgId,
                                            uint64_t inSgId,
                                            const std::string& resourceKey,
                                            bool showCardBodyHint,
                                            const std::string& hoveredSgName) {
        if (outSgId == inSgId || resourceKey.empty() ||
            !m_graph->getSubgraph(outSgId) || !m_graph->getSubgraph(inSgId)) {
            ed::RejectNewItem(ImColor(255, 128, 128), 1.0f);
            return;
        }

        const auto outSingleStub = !showCardBodyHint
            ? findSingleReplaceableStubOnProxyPin(outSgId, /*isOutput=*/true, resourceKey)
            : std::nullopt;
        const auto inSingleStub = !showCardBodyHint
            ? findSingleReplaceableStubOnProxyPin(inSgId, /*isOutput=*/false, resourceKey)
            : std::nullopt;

        // Direct ProxyPin -> ProxyPin between two single-stub pins replaces both stubs atomically!
        if (outSingleStub.has_value() && inSingleStub.has_value()) {
            if (ed::AcceptNewItem(ImColor(56, 189, 248), 1.2f)) {
                executeCommand(ReplaceVirtualStubCommand::forStubPair(*outSingleStub, *inSingleStub));
            } else {
                showLabel("+ Connect Subgraphs (Replace Stubs)", ImColor(24, 58, 72, 210));
            }
            return;
        }

        const auto outCands = collectCompatibleInnerPorts(*m_graph, outSgId, resourceKey, /*wantInput=*/false);
        const auto inCands = collectCompatibleInnerPorts(*m_graph, inSgId, resourceKey, /*wantInput=*/true);
        if (outCands.empty() || inCands.empty()) {
            if (showCardBodyHint) {
                showLabel("No compatible ports", ImColor(72, 28, 28, 210));
            }
            ed::RejectNewItem(ImColor(255, 128, 128), 1.0f);
            return;
        }

        if (outSingleStub.has_value() && inCands.size() == 1) {
            if (ed::AcceptNewItem(ImColor(56, 189, 248), 1.2f)) {
                if (inCands[0].is_virtual_stub) {
                    executeCommand(ReplaceVirtualStubCommand::forStubPair(*outSingleStub, inCands[0].node_id));
                } else {
                    executeCommand(std::make_unique<ReplaceVirtualStubCommand>(*outSingleStub, inCands[0].port_id));
                }
            } else {
                showLabel("+ Connect & Replace Stub", ImColor(24, 58, 72, 210));
            }
            return;
        }
        if (inSingleStub.has_value() && outCands.size() == 1) {
            if (ed::AcceptNewItem(ImColor(56, 189, 248), 1.2f)) {
                if (outCands[0].is_virtual_stub) {
                    executeCommand(ReplaceVirtualStubCommand::forStubPair(outCands[0].node_id, *inSingleStub));
                } else {
                    executeCommand(std::make_unique<ReplaceVirtualStubCommand>(*inSingleStub, outCands[0].port_id));
                }
            } else {
                showLabel("+ Connect & Replace Stub", ImColor(24, 58, 72, 210));
            }
            return;
        }

        if (outCands.size() == 1 && inCands.size() == 1) {
            const bool outStub = outCands[0].is_virtual_stub;
            const bool inStub = inCands[0].is_virtual_stub;
            if (outStub || inStub) {
                if (ed::AcceptNewItem(ImColor(56, 189, 248), 1.2f)) {
                    if (outStub && inStub) {
                        executeCommand(ReplaceVirtualStubCommand::forStubPair(outCands[0].node_id, inCands[0].node_id));
                    } else if (outStub) {
                        executeCommand(std::make_unique<ReplaceVirtualStubCommand>(outCands[0].node_id, inCands[0].port_id));
                    } else {
                        executeCommand(std::make_unique<ReplaceVirtualStubCommand>(inCands[0].node_id, outCands[0].port_id));
                    }
                } else {
                    showLabel("+ Connect & Replace Stub", ImColor(24, 58, 72, 210));
                }
                return;
            }
            const uint64_t fromP = outCands[0].port_id;
            const uint64_t toP = inCands[0].port_id;
            const bool exists = m_graph->connectionExists(fromP, toP);
            const ImColor color = exists ? ImColor(255, 128, 128) : ImColor(128, 255, 128);
            if (ed::AcceptNewItem(color, 1.2f)) {
                if (exists) {
                    executeCommand(std::make_unique<RemoveConnectionCommand>(fromP, toP));
                } else {
                    executeCommand(std::make_unique<AddConnectionCommand>(fromP, toP));
                }
            } else if (exists) {
                showLabel("- Remove Link", ImColor(48, 32, 32, 200));
            } else {
                const std::string lbl = showCardBodyHint
                    ? ("+ Connect with " + hoveredSgName)
                    : "+ Create Link";
                showLabel(lbl.c_str(), ImColor(32, 45, 32, 200));
            }
            return;
        }

        const std::string lbl = showCardBodyHint
            ? ("+ Connect with " + hoveredSgName + "...")
            : "+ Choose Ports...";
        if (ed::AcceptNewItem(ImColor(128, 255, 128), 1.2f)) {
            SubgraphPortChooserState st;
            st.anchorScreenPos = ImGui::GetMousePos();
            st.resourceKey = resourceKey;
            if (outSingleStub.has_value()) {
                const Node* stubN = m_graph->getNode(*outSingleStub);
                if (stubN && !stubN->input_ports.empty()) {
                    st.mode = PortChooserMode::SingleTarget;
                    st.fixedPortId = stubN->input_ports.front();
                    st.fixedIsInput = false;
                    st.targetSubgraphId = inSgId;
                    st.wantInput = true;
                }
            } else if (inSingleStub.has_value()) {
                const Node* stubN = m_graph->getNode(*inSingleStub);
                if (stubN && !stubN->output_ports.empty()) {
                    st.mode = PortChooserMode::SingleTarget;
                    st.fixedPortId = stubN->output_ports.front();
                    st.fixedIsInput = true;
                    st.targetSubgraphId = outSgId;
                    st.wantInput = false;
                }
            } else if (outCands.size() == 1) {
                st.mode = PortChooserMode::SingleTarget;
                st.fixedPortId = outCands[0].port_id;
                st.fixedIsInput = false;
                st.targetSubgraphId = inSgId;
                st.wantInput = true;
            } else if (inCands.size() == 1) {
                st.mode = PortChooserMode::SingleTarget;
                st.fixedPortId = inCands[0].port_id;
                st.fixedIsInput = true;
                st.targetSubgraphId = outSgId;
                st.wantInput = false;
            } else {
                st.mode = PortChooserMode::DualSubgraph;
                st.outSubgraphId = outSgId;
                st.inSubgraphId = inSgId;
                st.dualStep = 0;
                st.targetSubgraphId = outSgId;
                st.wantInput = false;
            }
            openSubgraphPortChooser(st);
        } else {
            showLabel(lbl.c_str(), ImColor(32, 45, 32, 200));
        }
    };

    if (ed::BeginCreate()) {
        ed::PinId start, end;
        if (ed::QueryNewLink(&start, &end)) {
            const auto startKind = IdUtils::classifyPinId(start);
            const auto endKind = IdUtils::classifyPinId(end);
            const auto startReal = resolveRealOrPortalPort(start);
            const auto endReal = resolveRealOrPortalPort(end);

            if (startReal.has_value() && endReal.has_value()) {
                uint64_t startId = *startReal;
                uint64_t endId = *endReal;

                m_selectedPortId = startId;

                if (m_graph->isInputPort(startId)) {
                    std::swap(startId, endId); // Ensure start is always output
                }

                if (!m_graph->isValidConnection(startId, endId)) {
                    ed::RejectNewItem(ImColor(255, 128, 128), 1.0f);
                } else {
                    const bool connectionExists = m_graph->connectionExists(startId, endId);
                    const ImColor color = connectionExists ? ImColor(255, 128, 128) : ImColor(128, 255, 128);

                    if (ed::AcceptNewItem(color, 1.0f)) {
                        if (connectionExists) {
                            executeCommand(std::make_unique<RemoveConnectionCommand>(startId, endId));
                        } else {
                            executeCommand(std::make_unique<AddConnectionCommand>(startId, endId));
                        }
                    } else {
                        if (connectionExists) {
                            showLabel("- Remove Link", ImColor(32, 45, 32, 180));
                        } else {
                            showLabel("+ Create Link", ImColor(32, 45, 32, 180));
                        }
                    }
                }
            } else if ((startReal.has_value() && endKind == IdUtils::PinIdKind::ProxyPin) ||
                       (endReal.has_value() && startKind == IdUtils::PinIdKind::ProxyPin)) {
                const uint64_t realPortId = startReal.has_value() ? *startReal : *endReal;
                const ed::PinId proxyEdPin = startReal.has_value() ? end : start;
                const ProxyPinHandleKey* pk = m_subgraphHandles.findProxyPin(IdUtils::fromProxyPinId(proxyEdPin));
                const Port* rp = m_graph->getPort(realPortId);
                if (!pk || !rp || rp->resource_key != pk->resource_key ||
                    pk->is_output != m_graph->isInputPort(realPortId)) {
                    ed::RejectNewItem(ImColor(255, 128, 128), 1.0f);
                } else {
                    handleRealToSubgraphDrop(realPortId, pk->subgraph_id, /*showCardBodyHint=*/false);
                }
            } else if (startKind == IdUtils::PinIdKind::ProxyPin && endKind == IdUtils::PinIdKind::ProxyPin) {
                const ProxyPinHandleKey* pkA = m_subgraphHandles.findProxyPin(IdUtils::fromProxyPinId(start));
                const ProxyPinHandleKey* pkB = m_subgraphHandles.findProxyPin(IdUtils::fromProxyPinId(end));
                if (!pkA || !pkB || pkA->subgraph_id == pkB->subgraph_id ||
                    pkA->is_output == pkB->is_output || pkA->resource_key != pkB->resource_key) {
                    ed::RejectNewItem(ImColor(255, 128, 128), 1.0f);
                } else {
                    const uint64_t outSg = pkA->is_output ? pkA->subgraph_id : pkB->subgraph_id;
                    const uint64_t inSg = pkA->is_output ? pkB->subgraph_id : pkA->subgraph_id;
                    handleSubgraphToSubgraphDrop(outSg, inSg, pkA->resource_key, /*showCardBodyHint=*/false, "");
                }
            } else {
                ed::RejectNewItem(ImColor(255, 128, 128), 1.0f);
            }
        }
        if (ed::QueryNewNode(&start)) {
            const ImVec2 dropScreen = ImGui::GetMousePos();
            const ImVec2 dropCanvas = ed::ScreenToCanvas(dropScreen);
            const std::optional<uint64_t> hitSgId = hitTestSubgraphCardAtCanvasPos(dropCanvas);
            const auto startKind = IdUtils::classifyPinId(start);
            const auto startReal = resolveRealOrPortalPort(start);

            if (hitSgId.has_value()) {
                // Card-body drop onto a visible Subgraph Card (Subgraphs spec §5.2, S5)
                const Subgraph* hitSg = m_graph->getSubgraph(*hitSgId);
                if (!hitSg) {
                    ed::RejectNewItem();
                } else if (startReal.has_value()) {
                    handleRealToSubgraphDrop(*startReal, *hitSgId, /*showCardBodyHint=*/true);
                } else if (startKind == IdUtils::PinIdKind::ProxyPin) {
                    const ProxyPinHandleKey* pk = m_subgraphHandles.findProxyPin(IdUtils::fromProxyPinId(start));
                    if (!pk || pk->subgraph_id == *hitSgId) {
                        ed::RejectNewItem();
                    } else {
                        const uint64_t outSg = pk->is_output ? pk->subgraph_id : *hitSgId;
                        const uint64_t inSg = pk->is_output ? *hitSgId : pk->subgraph_id;
                        handleSubgraphToSubgraphDrop(outSg, inSg, pk->resource_key,
                                                     /*showCardBodyHint=*/true, hitSg->name);
                    }
                } else {
                    ed::RejectNewItem();
                }
            } else if (hitTestNonSubgraphCardAtCanvasPos(dropCanvas)) {
                // Releasing wire over a regular node or portal body silently cancels (no Recipe Picker)
                ed::RejectNewItem();
            } else if (startReal.has_value()) {
                const uint64_t startPortId = *startReal;
                m_selectedPortId = startPortId;
                m_recipePickerProxyContext.reset();
                const Port* startPort = m_graph->getPort(startPortId);
                const bool shiftTerminal = ImGui::GetIO().KeyShift && startPort && !startPort->resource_key.empty();
                if (shiftTerminal) {
                    const bool srcIsInput = m_graph->isInputPort(startPortId);
                    const std::string resName = getResourceDisplayName(m_graph->getGameData(), startPort->resource_key);
                    const std::string hint = "+ Create " + resName + (srcIsInput ? " Import" : " Export");
                    showLabel(hint.c_str(), srcIsInput ? ImColor(24, 58, 72, 210) : ImColor(26, 62, 36, 210));
                    if (ed::AcceptNewItem(srcIsInput ? ImColor(56, 189, 248) : ImColor(63, 185, 80), 1.2f)) {
                        createConnectedVirtualTerminal(startPortId, Vec2{dropCanvas.x, dropCanvas.y});
                    }
                } else {
                    showLabel("Create Node", ImColor(32, 45, 32, 180));
                    if (ed::AcceptNewItem(ImColor(255, 255, 255), 0.7f)) {
                        ed::Suspend();
                        m_recipePickerReplaceNodeId.reset();
                        m_recipePicker.contextDismissed = false;
                        ImGui::OpenPopup("Create new node");
                        m_storedPopupPosition = dropScreen;
                        ed::Resume();
                    }
                }
            } else if (startKind == IdUtils::PinIdKind::ProxyPin) {
                const ProxyPinHandleKey* pk = m_subgraphHandles.findProxyPin(IdUtils::fromProxyPinId(start));
                if (!pk || pk->resource_key.empty()) {
                    ed::RejectNewItem(ImColor(255, 128, 128), 1.0f);
                } else {
                    const bool proxyIsInput = !pk->is_output;
                    const auto innerCands = collectCompatibleInnerPorts(
                        *m_graph, pk->subgraph_id, pk->resource_key, /*wantInput=*/proxyIsInput);
                    if (innerCands.empty()) {
                        ed::RejectNewItem(ImColor(255, 128, 128), 1.0f);
                    } else if (ImGui::GetIO().KeyShift) {
                        const std::string resName = getResourceDisplayName(m_graph->getGameData(), pk->resource_key);
                        const auto singleStub = findSingleReplaceableStubOnProxyPin(
                            pk->subgraph_id, pk->is_output, pk->resource_key);
                        const std::string hint = singleStub.has_value()
                            ? ("+ Promote " + resName + (proxyIsInput ? " Import" : " Export"))
                            : ("+ Create " + resName + (proxyIsInput ? " Import" : " Export"));
                        showLabel(hint.c_str(), proxyIsInput ? ImColor(24, 58, 72, 210) : ImColor(26, 62, 36, 210));
                        if (ed::AcceptNewItem(proxyIsInput ? ImColor(56, 189, 248) : ImColor(63, 185, 80), 1.2f)) {
                            if (singleStub.has_value()) {
                                // Promote the internal stub terminal directly onto this canvas at dropCanvas!
                                if (const Node* stubN = m_graph->getNode(*singleStub)) {
                                    const Vec2 curPos = stubN->position.isFinite() ? stubN->position : Vec2{0.0f, 0.0f};
                                    const auto& pList = proxyIsInput ? stubN->output_ports : stubN->input_ports;
                                    const uint64_t stubPortId = pList.empty() ? static_cast<uint64_t>(-1) : pList.front();
                                    executeCommand(std::make_unique<SetSubgraphMembershipCommand>(
                                        m_activeSubgraphId,
                                        std::vector<uint64_t>{stubN->id},
                                        std::vector<uint64_t>{},
                                        Vec2{dropCanvas.x - curPos.x, dropCanvas.y - curPos.y}));
                                    if (stubPortId != static_cast<uint64_t>(-1)) {
                                        m_openPinContextMenuDeferred = true;
                                        m_deferredPinContextPortId = stubPortId;
                                        m_deferredPinContextPos = dropScreen;
                                    }
                                }
                            } else {
                                const NodeKind kind = proxyIsInput ? NodeKind::ResourceSource : NodeKind::ResourceSink;
                                if (innerCands.size() == 1 && !innerCands[0].is_virtual_stub) {
                                    createConnectedVirtualTerminalForPorts(
                                        kind, pk->resource_key, {innerCands[0].port_id},
                                        Vec2{dropCanvas.x, dropCanvas.y}, /*openRatePopover=*/true);
                                } else {
                                    SubgraphPortChooserState st;
                                    st.mode = PortChooserMode::CreateVirtualTerminal;
                                    st.anchorScreenPos = dropScreen;
                                    st.targetSubgraphId = pk->subgraph_id;
                                    st.resourceKey = pk->resource_key;
                                    st.wantInput = proxyIsInput;
                                    st.pendingNodeCanvasPos = Vec2{dropCanvas.x, dropCanvas.y};
                                    st.pendingTerminalKind = kind;
                                    openSubgraphPortChooser(st);
                                }
                            }
                        }
                    } else {
                        showLabel("Create Node", ImColor(32, 45, 32, 180));
                        if (ed::AcceptNewItem(ImColor(255, 255, 255), 0.7f)) {
                            ed::Suspend();
                            m_selectedPortId = static_cast<uint64_t>(-1);
                            m_recipePickerProxyContext = *pk;
                            m_recipePickerReplaceNodeId.reset();
                            m_recipePicker.contextDismissed = false;
                            ImGui::OpenPopup("Create new node");
                            m_storedPopupPosition = dropScreen;
                            ed::Resume();
                        }
                    }
                }
            } else {
                ed::RejectNewItem(ImColor(255, 128, 128), 1.0f);
            }
        }
    }
    ed::EndCreate();

    if (ed::BeginDelete()) {
        // Collect all deletions first across all 5 canvas item kinds (Subgraphs spec §5.5, §6.3, S11)
        std::vector<uint64_t> nodesToDelete;
        std::vector<uint64_t> subgraphsToDelete;
        std::vector<uint64_t> portalsToDelete;
        std::vector<uint64_t> realLinksToDelete;
        std::vector<CrossingWaypointKey> visualLinksToDelete;

        ed::NodeId nodeId = 0;
        while (ed::QueryDeletedNode(&nodeId)) {
            const auto kind = IdUtils::classifyNodeId(nodeId);
            if (kind == IdUtils::NodeIdKind::RealNode && ed::AcceptDeletedItem()) {
                nodesToDelete.push_back(IdUtils::fromNodeId(nodeId));
            } else if (kind == IdUtils::NodeIdKind::SubgraphCard && ed::AcceptDeletedItem()) {
                subgraphsToDelete.push_back(IdUtils::fromSubgraphNodeId(nodeId));
            } else if (kind == IdUtils::NodeIdKind::BoundaryPortal && ed::AcceptDeletedItem()) {
                portalsToDelete.push_back(IdUtils::fromPortalNodeId(nodeId));
            }
        }

        ed::LinkId linkId = 0;
        while (ed::QueryDeletedLink(&linkId)) {
            const auto kind = IdUtils::classifyLinkId(linkId);
            if (kind == IdUtils::LinkIdKind::RealLink && ed::AcceptDeletedItem()) {
                realLinksToDelete.push_back(IdUtils::fromLinkId(linkId));
            } else if (kind == IdUtils::LinkIdKind::VisualLink && ed::AcceptDeletedItem()) {
                if (const CrossingWaypointKey* key = m_subgraphHandles.findVisualLink(IdUtils::fromVisualLinkId(linkId))) {
                    visualLinksToDelete.push_back(*key);
                }
            }
        }

        if (!realLinksToDelete.empty() || !visualLinksToDelete.empty() ||
            !nodesToDelete.empty() || !subgraphsToDelete.empty() || !portalsToDelete.empty()) {
            ensureCanvasViewFresh();

            // Deduplicate doomed nodes & subgraphs so connections/waypoints are never removed twice
            std::unordered_set<uint64_t> doomedSubgraphSet(subgraphsToDelete.begin(), subgraphsToDelete.end());
            std::unordered_set<uint64_t> doomedNodeSet(nodesToDelete.begin(), nodesToDelete.end());
            for (uint64_t sgId : subgraphsToDelete) {
                for (uint64_t descSg : m_graph->collectSubgraphDescendantSubgraphs(sgId)) {
                    doomedSubgraphSet.insert(descSg);
                }
                for (uint64_t descNode : m_graph->collectSubgraphDescendantNodes(sgId)) {
                    doomedNodeSet.insert(descNode);
                }
            }

            std::unordered_set<uint64_t> scheduledConnIds;
            std::unordered_set<CrossingWaypointKey> scheduledWpKeys;
            auto cmd = std::make_unique<CompositeCommand>("Delete Selection", CommandFlags{true, true});

            auto scheduleConnIfAlive = [&](uint64_t cid) {
                if (!scheduledConnIds.insert(cid).second) return;
                const Connection* c = m_graph->getConnection(cid);
                if (!c) return;
                const Port* fp = m_graph->getPort(c->from_port);
                const Port* tp = m_graph->getPort(c->to_port);
                if ((fp && doomedNodeSet.count(fp->node_id) > 0) ||
                    (tp && doomedNodeSet.count(tp->node_id) > 0)) {
                    return; // Removed and snapshotted by RemoveNodeCommand / DeleteSubgraphCommand
                }
                cmd->addCommand(std::make_unique<RemoveConnectionCommand>(c->from_port, c->to_port));
            };

            auto scheduleCrossingWpClearIfAlive = [&](const CrossingWaypointKey& key) {
                if (!scheduledWpKeys.insert(key).second) return;
                const bool touchesDoomedSg =
                    (key.from.kind == VisualEndpointKind::SubgraphProxyPin && doomedSubgraphSet.count(key.from.id) > 0) ||
                    (key.to.kind == VisualEndpointKind::SubgraphProxyPin && doomedSubgraphSet.count(key.to.id) > 0);
                if (touchesDoomedSg) {
                    return; // Removed and snapshotted by DeleteSubgraphCommand
                }
                if (const CrossingWaypointData* wpData = m_graph->getCrossingWaypoints(key)) {
                    cmd->addCommand(std::make_unique<SetCrossingWaypointsCommand>(key, *wpData, std::nullopt));
                }
            };

            for (uint64_t cid : realLinksToDelete) {
                scheduleConnIfAlive(cid);
            }
            for (const CrossingWaypointKey& key : visualLinksToDelete) {
                if (const VisualLinkView* vl = findCachedVisualLinkView(key)) {
                    for (uint64_t cid : vl->connection_ids) {
                        scheduleConnIfAlive(cid);
                    }
                }
                scheduleCrossingWpClearIfAlive(key);
            }
            for (uint64_t peerPortId : portalsToDelete) {
                if (const BoundaryPortalView* portal = findCachedPortalView(peerPortId)) {
                    for (uint64_t cid : portal->connection_ids) {
                        scheduleConnIfAlive(cid);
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
                    if (touchesPortal) {
                        scheduleCrossingWpClearIfAlive(vl.key);
                    }
                }
            }
            for (uint64_t id : nodesToDelete) {
                cmd->addCommand(std::make_unique<RemoveNodeCommand>(id));
            }
            for (uint64_t sgId : subgraphsToDelete) {
                cmd->addCommand(std::make_unique<DeleteSubgraphCommand>(sgId));
            }

            if (!cmd->isEmpty()) {
                executeCommand(std::move(cmd));
            }
        }
    }
    ed::EndDelete();
}

void FactoryNodeEditor::handleContextMenus() {
    ed::Suspend();
    auto ensureCanvasFocusedForMenu = [&]() {
        if (!m_isFocused) {
            ImGui::SetWindowFocus();
            m_isFocused = true;
        }
    };
    if (ed::ShowNodeContextMenu(&m_contextNodeId)) {
        ensureCanvasFocusedForMenu();
        const auto nodeKind = IdUtils::classifyNodeId(m_contextNodeId);
        if (nodeKind == IdUtils::NodeIdKind::RealNode) {
            const uint64_t nodeId = IdUtils::fromNodeId(m_contextNodeId);
            if (m_pendingMachineContextMenuNodeId == nodeId) {
                m_pendingMachineContextMenuNodeId = static_cast<uint64_t>(-1);
                openMachineConstraintPopover(nodeId, ImGui::GetMousePos());
            } else {
                commitActiveParamEdit();
                ImGui::OpenPopup("Node Context Menu");
                m_isNodeContextMenuInitialized = false;
            }
        } else if (nodeKind == IdUtils::NodeIdKind::SubgraphCard) {
            commitPendingEdits();
            ImGui::OpenPopup("Subgraph Context Menu");
        } else if (nodeKind == IdUtils::NodeIdKind::BoundaryPortal) {
            commitPendingEdits();
            ImGui::OpenPopup("Portal Context Menu");
        }
    }
    if (!ImGui::IsMouseReleased(ImGuiMouseButton_Right)) {
        m_pendingMachineContextMenuNodeId = static_cast<uint64_t>(-1);
    }
    auto openProxyPinAction = [&](ed::PinId proxyEdPin) {
        const ProxyPinHandleKey* pk = m_subgraphHandles.findProxyPin(IdUtils::fromProxyPinId(proxyEdPin));
        if (!pk) return;
        ensureCanvasViewFresh();
        const SubgraphCardView* card = findCachedSubgraphCardView(pk->subgraph_id);
        if (!card) return;
        const auto& pinVec = pk->is_output ? card->output_pins : card->input_pins;
        const ProxyPinView* foundPin = nullptr;
        for (const ProxyPinView& pv : pinVec) {
            if (pv.resource_key == pk->resource_key) {
                foundPin = &pv;
                break;
            }
        }
        if (!foundPin || foundPin->underlying_port_ids.empty()) return;
        commitActivePinConstraintEdit();
        if (foundPin->underlying_port_ids.size() == 1) {
            m_contextPinId = IdUtils::toPinId(foundPin->underlying_port_ids[0]);
            m_contextPinProxyOrigin = *pk;
            ImGui::OpenPopup("Pin Context Menu");
            m_isContextMenuInitialized = false;
        } else {
            m_contextProxyPinKey = *pk;
            m_proxyPinPopoverPos = ImGui::GetMousePos();
            m_openProxyPinPopoverDeferred = true;
            m_proxyPinMathSessions.clear();
            m_proxyPinEditBuffers.clear();
        }
    };
    ed::PinId clickedPinId = 0;
    if (ed::ShowPinContextMenu(&clickedPinId)) {
        ensureCanvasFocusedForMenu();
        const auto pinKind = IdUtils::classifyPinId(clickedPinId);
        if (pinKind == IdUtils::PinIdKind::RealPin) {
            commitActivePinConstraintEdit();
            m_contextPinId = clickedPinId;
            m_contextPinProxyOrigin.reset();
            ImGui::OpenPopup("Pin Context Menu");
            m_isContextMenuInitialized = false;
        } else if (pinKind == IdUtils::PinIdKind::ProxyPin) {
            openProxyPinAction(clickedPinId);
        }
    } else if (m_isFocused && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        if (ed::PinId dblPin = ed::GetDoubleClickedPin(); dblPin != ed::PinId::Invalid) {
            const auto pinKind = IdUtils::classifyPinId(dblPin);
            if (pinKind == IdUtils::PinIdKind::RealPin) {
                commitActivePinConstraintEdit();
                m_contextPinId = dblPin;
                m_contextPinProxyOrigin.reset();
                ImGui::OpenPopup("Pin Context Menu");
                m_isContextMenuInitialized = false;
            } else if (pinKind == IdUtils::PinIdKind::ProxyPin) {
                openProxyPinAction(dblPin);
            } else if (pinKind == IdUtils::PinIdKind::PortalPin) {
                const uint64_t peerPortId = IdUtils::fromPortalPinId(dblPin);
                ensureCanvasViewFresh();
                if (const BoundaryPortalView* portal = findCachedPortalView(peerPortId)) {
                    focusNode(portal->peer_node_id, /*zoomToFit=*/false);
                }
            }
        } else if (ed::NodeId dblNode = ed::GetDoubleClickedNode(); dblNode != ed::NodeId::Invalid) {
            const auto nodeKind = IdUtils::classifyNodeId(dblNode);
            if (nodeKind == IdUtils::NodeIdKind::SubgraphCard) {
                enterSubgraph(IdUtils::fromSubgraphNodeId(dblNode), /*recordHistory=*/true);
            } else if (nodeKind == IdUtils::NodeIdKind::BoundaryPortal) {
                const uint64_t peerPortId = IdUtils::fromPortalNodeId(dblNode);
                ensureCanvasViewFresh();
                if (const BoundaryPortalView* portal = findCachedPortalView(peerPortId)) {
                    focusNode(portal->peer_node_id, /*zoomToFit=*/false);
                }
            }
        }
    }
    if (ed::ShowWaypointContextMenu(&m_contextWaypointLinkId, &m_contextWaypointIndex)) {
        ensureCanvasFocusedForMenu();
        ImGui::OpenPopup("Waypoint Context Menu");
    }
    if (ed::ShowLinkContextMenu(&m_contextLinkId, &m_contextLinkCanvasPos, &m_contextLinkInsertIndex)) {
        ensureCanvasFocusedForMenu();
        ImGui::OpenPopup("Link Context Menu");
    }
    ed::Resume();

    if (ed::ShowBackgroundContextMenu()) {
        ed::Suspend();
        ensureCanvasFocusedForMenu();
        m_recipePickerReplaceNodeId.reset();
        m_recipePicker.contextDismissed = false;
        ImGui::OpenPopup("Create new node");
        m_storedPopupPosition = ImGui::GetMousePos();
        m_selectedPortId = static_cast<uint64_t>(-1);
        m_recipePickerProxyContext.reset();
        ed::Resume();
    }
}

void FactoryNodeEditor::handlePopups() {
    ed::Suspend();

    if (m_openReplaceRecipePickerDeferred) {
        m_openReplaceRecipePickerDeferred = false;
        commitPendingEdits();
        m_recipePicker.contextDismissed = false;
        m_selectedPortId = static_cast<uint64_t>(-1);
        m_recipePickerProxyContext.reset();
        m_storedPopupPosition = ImGui::GetMousePos();
        ImGui::OpenPopup("Create new node");
    }

    if (m_showFitViewConfirmation) {
        ImGui::OpenPopup("Confirm Fit View");
        m_showFitViewConfirmation = false;
    }
    if (m_openMachineConstraintPopover) {
        m_openMachineConstraintPopover = false;
        commitActiveParamEdit();
        commitActivePinConstraintEdit();
        ImGui::SetNextWindowPos(m_machineConstraintPopoverPos, ImGuiCond_Appearing);
        ImGui::OpenPopup("Machine Constraint Popover");
        m_isMachineConstraintPopoverInitialized = false;
    }
    if (m_openPinContextMenuDeferred) {
        m_openPinContextMenuDeferred = false;
        commitActiveParamEdit();
        commitActiveMachineConstraintEdit();
        commitActivePinConstraintEdit();
        m_contextPinId = IdUtils::toPinId(m_deferredPinContextPortId);
        ImGui::SetNextWindowPos(m_deferredPinContextPos, ImGuiCond_Appearing);
        ImGui::OpenPopup("Pin Context Menu");
        m_isContextMenuInitialized = false;
    }

    ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));

    if (ImGui::BeginPopupModal("Confirm Fit View", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("The graph contains %zu nodes.", m_graph->getNodes().size());
        ImGui::TextColored(ImVec4(1.0f, 0.4f, 0.4f, 1.0f), "Drawing this many nodes might cause a freeze, crash, or very low FPS.");
        ImGui::Text("Do you want to continue?");

        ImGui::Separator();

        if (ImGui::Button("Yes", ImVec2(120, 0))) {
            fitView(true);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("No", ImVec2(120, 0))) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    const bool showDebug = SettingsManager::instance().getSettings().showDebugInfo;
    const auto& gameData = m_graph->getGameData();
    auto fontSize = ImGui::GetFontSize();
    if (ImGui::BeginPopup("Node Context Menu")) {
        auto node = m_graph->getNode(IdUtils::fromNodeId(m_contextNodeId));
        if (node) {
            m_isNodeContextMenuInitialized = true;
            if (node->isVirtualTerminal()) {
                const bool isSource = (node->kind == NodeKind::ResourceSource);
                if (const Resource* res = gameData.findResource(node->virtual_resource_key)) {
                    ImGui::Image(IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                                 ImVec2(fontSize, fontSize));
                    ImGui::SameLine();
                }
                ImGui::Text("%s", node->name.c_str());
                ImGui::SameLine();
                ImGui::TextDisabled(isSource ? "(Import)" : "(Export)");
                if (node->muted) {
                    ImGui::SameLine();
                    ImGui::TextDisabled("[MUTED]");
                }
                if (node->is_unresolved) {
                    ImGui::SameLine();
                    ImGui::TextColored(evalStatusColor(gamedata::EvalStatus::ERROR), "[UNRESOLVED]");
                }
                ImGui::Separator();

                const auto& portList = isSource ? node->output_ports : node->input_ports;
                if (!portList.empty() && ImGui::MenuItem("Edit Rate Constraint...")) {
                    openPinConstraintPopover(portList.front(), ImGui::GetMousePos());
                }
                if (ImGui::MenuItem(node->muted ? "Unmute Terminal" : "Mute Terminal", "M")) {
                    executeCommand(std::make_unique<ToggleNodeMutedCommand>(node->id, node->muted, !node->muted));
                    node = m_graph->getNode(IdUtils::fromNodeId(m_contextNodeId));
                }
                if (node && node->subgraph_id != kRootSubgraphId) {
                    bool localOnly = node->local_only;
                    if (ImGui::MenuItem("Local Only (Hide from Subgraph Card)", nullptr, localOnly)) {
                        executeCommand(std::make_unique<SetNodeLocalOnlyCommand>(node->id, localOnly, !localOnly));
                        node = m_graph->getNode(IdUtils::fromNodeId(m_contextNodeId));
                    }
                }
                if (node && ImGui::MenuItem("Delete Terminal")) {
                    const uint64_t doomedId = node->id;
                    executeCommand(std::make_unique<RemoveNodeCommand>(doomedId));
                    node = nullptr;
                }
                if (node) {
                    const bool inSelection = std::find(m_selectedNodeIds.begin(), m_selectedNodeIds.end(), node->id) != m_selectedNodeIds.end();
                    const std::vector<uint64_t> actNodes = inSelection ? m_selectedNodeIds : std::vector<uint64_t>{node->id};
                    const std::vector<uint64_t> actSgs = inSelection ? m_selectedSubgraphIds : std::vector<uint64_t>{};
                    ImGui::Separator();
                    if (ImGui::MenuItem("Group into Subgraph", "Ctrl+G")) {
                        selectCanvasItems(actNodes, actSgs, /*append=*/false);
                        groupSelectedIntoSubgraph();
                        node = nullptr;
                    }
                    if (node) {
                        drawMoveToSubgraphMenuItems(actNodes, actSgs);
                        node = m_graph->getNode(IdUtils::fromNodeId(m_contextNodeId));
                    }
                    if (node && (m_selectedNodeIds.size() + m_selectedSubgraphIds.size() + m_selectedPortalIds.size() >= 2)) {
                        if (ImGui::MenuItem("Auto-Arrange Selection", "Ctrl+L")) {
                            autoArrange(/*wholeCanvasOnly=*/false);
                            node = m_graph->getNode(IdUtils::fromNodeId(m_contextNodeId));
                        }
                    }
                }
                if (showDebug && node) {
                    ImGui::Separator();
                    ImGui::TextDisabled("Debug Info");
                    ImGui::Text("Node ID: %" PRIu64, node->id);
                    ImGui::Text("Kind: %s", nodeKindToString(node->kind));
                    ImGui::Text("Resource: %s", node->virtual_resource_key.c_str());
                }
                ImGui::EndPopup();
                ed::Resume();
                return;
            }
            if (const Machine* nodeMach = gameData.findMachine(node->machine_key)) {
                const std::string variantId = resolveNodeMachineVariantIconId(*m_graph, *node);
                ImTextureID icon = variantId.empty()
                    ? IconCache::instance().getMachineIcon(m_iconPackageId, *nodeMach)
                    : IconCache::instance().getMachineIcon(m_iconPackageId, *nodeMach, variantId);
                ImGui::Image(icon, ImVec2(fontSize, fontSize));
                ImGui::SameLine();
            }
            ImGui::Text("%s", node->name.c_str());
            if (node->muted) {
                ImGui::SameLine();
                ImGui::TextDisabled("[MUTED]");
            }

            const gamedata::NodeEval* nodeEval = m_graph->getNodeEval(node->id);
            const gamedata::NodeMetricsResult* nodeMetrics = m_solver->getNodeMetrics(node->id);
            gamedata::EvalStatus evalStatus = nodeEval ? nodeEval->status : gamedata::EvalStatus::OK;
            if (node->is_unresolved) evalStatus = gamedata::EvalStatus::ERROR;
            if (evalStatus != gamedata::EvalStatus::OK) {
                ImGui::SameLine();
                ImGui::TextColored(evalStatusColor(evalStatus), "[%s]",
                                   node->is_unresolved ? "UNRESOLVED" : evalStatusLabel(evalStatus));
            }

            ImGui::Separator();

            if (nodeEval && !nodeEval->messages.empty()) {
                for (const auto& msg : nodeEval->messages) {
                    ImGui::PushTextWrapPos(240.0f);
                    ImGui::TextColored(evalStatusColor(msg.severity), "%s: %s",
                                       evalStatusLabel(msg.severity), msg.text.c_str());
                    ImGui::PopTextWrapPos();
                }
                ImGui::Separator();
            }
            if (nodeMetrics && !nodeMetrics->messages.empty()) {
                for (const auto& msg : nodeMetrics->messages) {
                    ImGui::PushTextWrapPos(240.0f);
                    ImGui::TextColored(evalStatusColor(msg.severity), "%s: %s",
                                       evalStatusLabel(msg.severity), msg.text.c_str());
                    ImGui::PopTextWrapPos();
                }
                ImGui::Separator();
            }

            drawMachineSelectorRow(*node, 200.0f, "##pref_machine_ctx");
            node = m_graph->getNode(IdUtils::fromNodeId(m_contextNodeId));
            if (!node) {
                ImGui::EndPopup();
                ed::Resume();
                return;
            }

            // Schema-defined node parameters (profile)
            ImGui::Separator();
            drawNodeParameters(node->id, /*onlyBodyPlacement=*/false, /*inNodeBody=*/false, 200.0f, nullptr);
            ImGui::Separator();

            if (ImGui::MenuItem("Replace Recipe...")) {
                const uint64_t targetId = node->id;
                ImGui::CloseCurrentPopup();
                openReplaceRecipePicker(targetId);
            }
            if (ImGui::MenuItem("Machine Constraint...")) {
                openMachineConstraintPopover(node->id, ImGui::GetMousePos());
            }
            if (ImGui::MenuItem(node->muted ? "Unmute Node" : "Mute Node", "M")) {
                executeCommand(std::make_unique<ToggleNodeMutedCommand>(node->id, node->muted, !node->muted));
                node = m_graph->getNode(IdUtils::fromNodeId(m_contextNodeId));
            }
            if (ImGui::MenuItem("Delete Node")) {
                const uint64_t doomedId = node->id;
                executeCommand(std::make_unique<RemoveNodeCommand>(doomedId));
                node = nullptr;
            }

            if (node) {
                const bool inSelection = std::find(m_selectedNodeIds.begin(), m_selectedNodeIds.end(), node->id) != m_selectedNodeIds.end();
                const std::vector<uint64_t> actNodes = inSelection ? m_selectedNodeIds : std::vector<uint64_t>{node->id};
                const std::vector<uint64_t> actSgs = inSelection ? m_selectedSubgraphIds : std::vector<uint64_t>{};
                ImGui::Separator();
                if (ImGui::MenuItem("Group into Subgraph", "Ctrl+G")) {
                    selectCanvasItems(actNodes, actSgs, /*append=*/false);
                    groupSelectedIntoSubgraph();
                    node = nullptr;
                }
                if (node) {
                    drawMoveToSubgraphMenuItems(actNodes, actSgs);
                }
                if (m_selectedNodeIds.size() + m_selectedSubgraphIds.size() + m_selectedPortalIds.size() >= 2) {
                    if (ImGui::MenuItem("Auto-Arrange Selection", "Ctrl+L")) {
                        autoArrange(/*wholeCanvasOnly=*/false);
                    }
                }
            }

            node = m_graph->getNode(IdUtils::fromNodeId(m_contextNodeId));
            if (showDebug && node) {
                ImGui::Separator();
                ImGui::TextDisabled("Debug Info");
                ImGui::Text("Node ID: %" PRIu64, node->id);
                ImGui::Text("Recipe Key: %s", node->selected_recipe_key.c_str());
                ImGui::Text("Machine Key: %s", node->machine_key.c_str());
                ImGui::Text("Machine Count: %.4f", node->machine_count);
            }
        }
        ImGui::EndPopup();
    } else if (m_isNodeContextMenuInitialized) {
        commitActiveParamEdit();
        m_isNodeContextMenuInitialized = false;
    }

    if (ImGui::BeginPopup("Subgraph Context Menu")) {
        const uint64_t sgId = (IdUtils::classifyNodeId(m_contextNodeId) == IdUtils::NodeIdKind::SubgraphCard)
            ? IdUtils::fromSubgraphNodeId(m_contextNodeId)
            : kRootSubgraphId;
        const Subgraph* sg = (sgId != kRootSubgraphId) ? m_graph->getSubgraph(sgId) : nullptr;
        ensureCanvasViewFresh();
        const SubgraphCardView* card = sg ? findCachedSubgraphCardView(sg->id) : nullptr;
        if (sg) {
            if (card && card->resolved_icon_kind == SubgraphIconKind::Resource) {
                if (const Resource* res = gameData.findResource(card->resolved_icon_id)) {
                    ImGui::Image(IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                                 ImVec2(fontSize, fontSize));
                    ImGui::SameLine();
                }
            } else if (card && card->resolved_icon_kind == SubgraphIconKind::Machine) {
                if (const Machine* mach = gameData.findMachine(card->resolved_icon_id)) {
                    ImGui::Image(IconCache::instance().getMachineIcon(m_iconPackageId, *mach),
                                 ImVec2(fontSize, fontSize));
                    ImGui::SameLine();
                }
            }
            ImGui::TextUnformatted(sg->name.empty() ? "Subgraph" : sg->name.c_str());
            if (sg->muted || m_graph->isSubgraphEffectivelyMuted(sg->id)) {
                ImGui::SameLine();
                ImGui::TextDisabled("[MUTED]");
            }
            ImGui::Separator();

            if (ImGui::MenuItem("Step Into", "E")) {
                const uint64_t enterId = sg->id;
                ImGui::CloseCurrentPopup();
                setActiveSubgraphId(enterId);
                sg = nullptr;
            }
            if (sg) {
                if (ImGui::MenuItem("Rename...", "F2")) {
                    const uint64_t targetSgId = sg->id;
                    ImGui::CloseCurrentPopup();
                    openRenameSubgraphPopup(targetSgId);
                }
                const bool inSelection = std::find(m_selectedSubgraphIds.begin(), m_selectedSubgraphIds.end(), sg->id) != m_selectedSubgraphIds.end();
                const std::vector<uint64_t> actNodes = inSelection ? m_selectedNodeIds : std::vector<uint64_t>{};
                const std::vector<uint64_t> actSgs = inSelection ? m_selectedSubgraphIds : std::vector<uint64_t>{sg->id};

                if (ImGui::MenuItem("Ungroup Subgraph", "Ctrl+Shift+G")) {
                    selectCanvasItems({}, {sg->id}, /*append=*/false);
                    ungroupSelectedSubgraphs();
                    sg = nullptr;
                }
                if (sg && (actNodes.size() + actSgs.size() > 1 || true)) {
                    if (ImGui::MenuItem("Group into Subgraph", "Ctrl+G")) {
                        selectCanvasItems(actNodes, actSgs, /*append=*/false);
                        groupSelectedIntoSubgraph();
                        sg = nullptr;
                    }
                }
                if (sg) {
                    drawMoveToSubgraphMenuItems(actNodes, actSgs);
                    sg = m_graph->getSubgraph(sgId);
                }
                if (sg && (m_selectedNodeIds.size() + m_selectedSubgraphIds.size() + m_selectedPortalIds.size() >= 2)) {
                    if (ImGui::MenuItem("Auto-Arrange Selection", "Ctrl+L")) {
                        autoArrange(/*wholeCanvasOnly=*/false);
                        sg = m_graph->getSubgraph(sgId);
                    }
                }
            }
            if (sg) {
                ImGui::Separator();
                bool hideUnwired = sg->hide_unwired_pins;
                if (ImGui::MenuItem("Hide Unwired Pins", nullptr, hideUnwired)) {
                    executeCommand(SetSubgraphStyleCommand::hideUnwiredPins(sg->id, hideUnwired, !hideUnwired));
                    sg = m_graph->getSubgraph(sgId);
                    ensureCanvasViewFresh();
                    card = findCachedSubgraphCardView(sgId);
                }
                if (sg && card) {
                    std::unordered_set<uint64_t> stubSet;
                    for (const ProxyPinView& p : card->input_pins) {
                        for (uint64_t tid : p.stub_terminal_ids) stubSet.insert(tid);
                    }
                    for (const ProxyPinView& p : card->output_pins) {
                        for (uint64_t tid : p.stub_terminal_ids) stubSet.insert(tid);
                    }
                    if (!stubSet.empty()) {
                        char promLbl[96];
                        std::snprintf(promLbl, sizeof(promLbl), "Promote Terminals to Parent (%zu)", stubSet.size());
                        if (ImGui::MenuItem(promLbl)) {
                            promoteSubgraphStubTerminalsToParent(sg->id);
                            sg = m_graph->getSubgraph(sgId);
                            ensureCanvasViewFresh();
                            card = findCachedSubgraphCardView(sgId);
                        }
                        char unplugLbl[96];
                        std::snprintf(unplugLbl, sizeof(unplugLbl), "Unplug Internal Terminals (%zu)", stubSet.size());
                        if (sg && ImGui::MenuItem(unplugLbl)) {
                            unplugSubgraphStubTerminals(sg->id);
                            sg = m_graph->getSubgraph(sgId);
                            ensureCanvasViewFresh();
                            card = findCachedSubgraphCardView(sgId);
                        }
                    }
                }
            }
            if (sg) {
                if (ImGui::MenuItem(sg->muted ? "Unmute Subgraph" : "Mute Subgraph", "M")) {
                    executeCommand(std::make_unique<ToggleSubgraphMutedCommand>(sg->id, sg->muted, !sg->muted));
                    sg = m_graph->getSubgraph(sgId);
                }
                if (ImGui::MenuItem("Delete Subgraph", "Del")) {
                    const uint64_t doomedSg = sg->id;
                    executeCommand(std::make_unique<DeleteSubgraphCommand>(doomedSg));
                    sg = nullptr;
                }
            }
            if (showDebug && sg) {
                ImGui::Separator();
                ImGui::TextDisabled("Debug Info");
                ImGui::Text("Subgraph ID: %" PRIu64, sg->id);
                ImGui::Text("Parent ID: %" PRIu64, sg->parent_id);
                if (card) {
                    ImGui::Text("Nodes: %zu (%zu terminals), Subgraphs: %zu",
                                card->total_recipe_nodes, card->total_virtual_terminals, card->total_nested_subgraphs);
                }
            }
        }
        ImGui::EndPopup();
    }

    if (ImGui::BeginPopup("Portal Context Menu")) {
        const uint64_t peerPortId = (IdUtils::classifyNodeId(m_contextNodeId) == IdUtils::NodeIdKind::BoundaryPortal)
            ? IdUtils::fromPortalNodeId(m_contextNodeId)
            : static_cast<uint64_t>(-1);
        ensureCanvasViewFresh();
        const BoundaryPortalView* portal = (peerPortId != static_cast<uint64_t>(-1))
            ? findCachedPortalView(peerPortId)
            : nullptr;
        if (portal) {
            if (const Resource* res = gameData.findResource(portal->resource_key)) {
                ImGui::Image(IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                             ImVec2(fontSize, fontSize));
                ImGui::SameLine();
            }
            ImGui::Text("Portal: %s", portal->peer_label.c_str());
            ImGui::SameLine();
            ImGui::TextDisabled(portal->is_incoming ? "(Incoming)" : "(Outgoing)");
            {
                ScopedFont mf(FontRegistry::resolveMathFont());
                const std::string rateStr = "Total Rate: " +
                    formatResourceValueWithUnit(*m_graph, portal->resource_key, portal->total_rate);
                ImGui::TextDisabled("%s", rateStr.c_str());
            }
            ImGui::Separator();
            if (ImGui::MenuItem("Go to Peer Node", "E")) {
                const uint64_t targetNodeId = portal->peer_node_id;
                ImGui::CloseCurrentPopup();
                focusNode(targetNodeId, /*zoomToFit=*/false);
            }
            if (ImGui::MenuItem(portal->is_incoming ? "Detach to Local Import" : "Detach to Local Export")) {
                ImGui::CloseCurrentPopup();
                detachPortalToVirtualTerminal(peerPortId);
            }
            if (m_selectedNodeIds.size() + m_selectedSubgraphIds.size() + m_selectedPortalIds.size() >= 2) {
                if (ImGui::MenuItem("Auto-Arrange Selection", "Ctrl+L")) {
                    ImGui::CloseCurrentPopup();
                    autoArrange(/*wholeCanvasOnly=*/false);
                }
            }
            char discLbl[96];
            std::snprintf(discLbl, sizeof(discLbl), "Disconnect Portal (%zu %s)",
                          portal->connection_ids.size(),
                          portal->connection_ids.size() == 1 ? "wire" : "wires");
            if (ImGui::MenuItem(discLbl, "Del")) {
                if (auto cmd = buildDisconnectPortalCommand(peerPortId)) {
                    executeCommand(std::move(cmd));
                }
            }
        }
        ImGui::EndPopup();
    }
    if (ImGui::BeginPopup("Machine Constraint Popover")) {
        auto node = m_graph->getNode(m_machineConstraintNodeId);
        if (node) {
            if (!m_isMachineConstraintPopoverInitialized) {
                m_machineConstraintOriginalExpr = node->machine_constraint_expr;
                m_machineConstraintCurrentExpr = node->machine_constraint_expr;
                std::snprintf(m_machineConstraintBuf, sizeof(m_machineConstraintBuf), "%s",
                              node->machine_constraint_expr.c_str());
                m_machineConstraintEdited = false;
                m_machineConstraintCurrentValid = node->machine_constraint_error.empty();
                m_machineMathSession.clear();
                m_isMachineConstraintPopoverInitialized = true;
            }

            if (const Machine* nodeMach = gameData.findMachine(node->machine_key)) {
                const std::string variantId = resolveNodeMachineVariantIconId(*m_graph, *node);
                ImTextureID icon = variantId.empty()
                    ? IconCache::instance().getMachineIcon(m_iconPackageId, *nodeMach)
                    : IconCache::instance().getMachineIcon(m_iconPackageId, *nodeMach, variantId);
                ImGui::Image(icon, ImVec2(fontSize, fontSize));
                ImGui::SameLine();
            }
            ImGui::Text("%s", node->name.c_str());
            ImGui::SameLine();
            ImGui::TextDisabled("(Machines)");
            ImGui::Separator();

            ImGui::TextUnformatted("Machine Count:");
            const bool hugeGraph = m_graph->getNodes().size() >= 1000;

            MathInputConfig mcfg;
            mcfg.label = "##machine_constraint";
            mcfg.width = 210.0f;
            mcfg.stored_formula = node->machine_constraint_expr;
            mcfg.edit_formula = m_machineConstraintBuf;
            mcfg.stored_error = node->machine_constraint_error;
            mcfg.placeholder = "Unlimited";
            mcfg.eval_options.allow_negative = false;
            mcfg.display_precision = m_graph->getDisplayPrecision();
            mcfg.allow_empty = true;
            mcfg.auto_focus = ImGui::IsWindowAppearing();
            mcfg.show_inline_preview = true;
            mcfg.always_edit_mode = true;
            mcfg.use_external_buffer = true;
            mcfg.external_buf = m_machineConstraintBuf;
            mcfg.external_buf_size = sizeof(m_machineConstraintBuf);

            MathInputResult mres = drawMathInput(m_machineMathSession, mcfg);
            if (mres.text_changed) {
                m_machineConstraintEdited = true;
                m_machineConstraintCurrentValid = mres.valid;
                if (mres.valid) {
                    m_machineConstraintCurrentExpr = mres.current_text;
                    if (!hugeGraph) {
                        m_graph->setNodeMachineConstraintExpr(node->id, m_machineConstraintCurrentExpr);
                        runSolve(/*updateDebugTiming=*/false);
                    }
                }
            }

            if (mres.cancelled ||
                (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
                 ImGui::IsKeyPressed(ImGuiKey_Escape))) {
                if (m_machineConstraintEdited && !hugeGraph) {
                    m_graph->setNodeMachineConstraintExpr(node->id, m_machineConstraintOriginalExpr);
                    runSolve(/*updateDebugTiming=*/false);
                }
                m_machineConstraintEdited = false;
                m_machineConstraintCurrentExpr = m_machineConstraintOriginalExpr;
                m_machineMathSession.clear();
                ImGui::CloseCurrentPopup();
                m_isMachineConstraintPopoverInitialized = false;
            } else if (mres.committed) {
                if (mres.enter_pressed && mres.valid) {
                    m_machineConstraintEdited = true;
                    m_machineConstraintCurrentExpr = mres.current_text;
                    m_machineConstraintCurrentValid = true;
                }
                commitActiveMachineConstraintEdit();
                if (mres.enter_pressed) {
                    ImGui::CloseCurrentPopup();
                    m_isMachineConstraintPopoverInitialized = false;
                }
            }

            node = m_graph->getNode(m_machineConstraintNodeId);
            if (node) {
                if (!node->machine_constraint_error.empty() && !m_machineConstraintEdited) {
                    ImGui::PushTextWrapPos(240.0f);
                    ImGui::TextColored(ImVec4(0.95f, 0.35f, 0.35f, 1.0f),
                                       "INVALID FORMULA: %s", node->machine_constraint_error.c_str());
                    ImGui::PopTextWrapPos();
                }

                ImGui::Spacing();
                const ConstraintMode resolvedMode = m_solver->getResolvedNodeConstraintMode(node->id);
                char autoLabel[64];
                if (node->machine_constraint_mode == ConstraintMode::AUTO && resolvedMode != ConstraintMode::AUTO) {
                    snprintf(autoLabel, sizeof(autoLabel), "Auto (%s)", constraintModeToString(resolvedMode));
                } else {
                    snprintf(autoLabel, sizeof(autoLabel), "Auto");
                }

                const bool hasNumericMachineConstraint =
                    (node->machine_constraint >= 0.0) ||
                    (m_machineConstraintEdited && m_machineConstraintCurrentValid && !m_machineConstraintCurrentExpr.empty());

                ImGui::TextUnformatted("Constraint Mode:");
                auto modeOption = [&](const char* label, const ConstraintMode mode, bool disabled) {
                    const bool selected = (node->machine_constraint_mode == mode);
                    ImGui::BeginDisabled(disabled);
                    if (ImGui::RadioButton(label, selected) && !selected) {
                        if (hasPendingMachineConstraintEdit()) {
                            executeCommand(std::make_unique<SetNodeMachineConstraintCommand>(
                                node->id, m_machineConstraintOriginalExpr, m_machineConstraintCurrentExpr,
                                node->machine_constraint_mode, mode));
                            m_machineConstraintOriginalExpr = m_machineConstraintCurrentExpr;
                            m_machineConstraintEdited = false;
                            m_machineMathSession.edited = false;
                        } else {
                            executeCommand(std::make_unique<SetNodeMachineConstraintCommand>(
                                node->id, node->machine_constraint_expr, node->machine_constraint_expr,
                                node->machine_constraint_mode, mode));
                        }
                        node = m_graph->getNode(m_machineConstraintNodeId);
                    }
                    ImGui::EndDisabled();
                    if (disabled && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                        ImGui::SetTooltip("Push requires a numeric machine count (>= 0)");
                    }
                };
                modeOption(autoLabel, ConstraintMode::AUTO, false);
                modeOption("Limit (Cap)", ConstraintMode::LIMIT, false);
                modeOption("Target (Pull)", ConstraintMode::TARGET, false);
                modeOption("Push (Force Downstream)", ConstraintMode::PUSH, !hasNumericMachineConstraint);

                if (node) {
                    ImGui::Spacing();
                    const bool hasAnyConstraint =
                        !node->machine_constraint_expr.empty() ||
                        node->machine_constraint_mode != ConstraintMode::AUTO ||
                        (m_machineConstraintEdited && !m_machineConstraintCurrentExpr.empty());
                    ImGui::BeginDisabled(!hasAnyConstraint);
                    if (ImGui::SmallButton("Clear##clear_machine_constraint")) {
                        executeCommand(std::make_unique<SetNodeMachineConstraintCommand>(
                            node->id, m_machineConstraintOriginalExpr, "",
                            node->machine_constraint_mode, ConstraintMode::AUTO));
                        m_machineConstraintOriginalExpr.clear();
                        m_machineConstraintCurrentExpr.clear();
                        m_machineConstraintBuf[0] = '\0';
                        m_machineConstraintEdited = false;
                        m_machineConstraintCurrentValid = true;
                        m_machineMathSession.clear();
                        node = m_graph->getNode(m_machineConstraintNodeId);
                    }
                    ImGui::EndDisabled();
                }

                if (node) {
                    ImGui::Separator();
                    const std::string actualStr = numfmt::formatNumber(node->machine_count, m_graph->getDisplayPrecision());
                    ImGui::TextDisabled("Current Machines:");
                    ImGui::SameLine();
                    {
                        ScopedFont mathFontScope(FontRegistry::resolveMathFont());
                        ImGui::TextDisabled("%s", actualStr.c_str());
                    }
                    const double sat = m_solver->getNodeGoalSaturation(node->id);
                    if (sat >= 0.0) {
                        {
                            ScopedFont mathFontScope(FontRegistry::resolveMathFont());
                            if (m_solver->isNodeGoalBottlenecked(node->id)) {
                                ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.2f, 1.0f),
                                                   "Goal Saturation: %.1f%% (Bottlenecked)", sat * 100.0);
                            } else {
                                ImGui::TextColored(ImVec4(0.35f, 0.85f, 0.35f, 1.0f),
                                                   "Goal Saturation: %.1f%%", sat * 100.0);
                            }
                        }
                        if (m_solver->isNodeGoalBottlenecked(node->id)) {
                            const auto& causes = m_solver->getNodeBottleneckCauses(node->id);
                            const std::string causeSummary = formatBottleneckCausesSummary(*m_graph, causes);
                            if (!causeSummary.empty()) {
                                ImGui::PushTextWrapPos(240.0f);
                                ImGui::TextColored(theme::getActiveThemePalette().glyphLimitActive,
                                                   "%s", causeSummary.c_str());
                                ImGui::PopTextWrapPos();
                            }
                            uint64_t primaryCauseNode = static_cast<uint64_t>(-1);
                            for (const auto& c : causes) {
                                if (c.node_id != static_cast<uint64_t>(-1)) {
                                    primaryCauseNode = c.node_id;
                                    break;
                                }
                            }
                            if (primaryCauseNode != static_cast<uint64_t>(-1) &&
                                ImGui::SmallButton("Go to Cause##mc_pop_cause")) {
                                focusNode(primaryCauseNode, /*zoomToFit=*/false);
                                ImGui::CloseCurrentPopup();
                            }
                        }
                    }
                }
            }
        }
        ImGui::EndPopup();
    } else if (m_isMachineConstraintPopoverInitialized) {
        if (m_machineConstraintEdited && !m_machineConstraintCurrentValid) {
            if (m_graph->getNodes().size() < 1000) {
                m_graph->setNodeMachineConstraintExpr(m_machineConstraintNodeId, m_machineConstraintOriginalExpr);
                runSolve(/*updateDebugTiming=*/false);
            }
        } else {
            commitActiveMachineConstraintEdit();
        }
        m_isMachineConstraintPopoverInitialized = false;
        m_machineMathSession.clear();
    }

    if (ImGui::BeginPopup("Pin Context Menu")) {
        auto port = m_graph->getPort(IdUtils::fromPinId(m_contextPinId));
        if (port) {
            if (!m_isContextMenuInitialized) {
                m_contextPinOriginalExpr = port->constraint_expr;
                m_contextPinOriginalUnit = port->constraint_expr_unit;
                const std::string editExpr = m_graph->getPortConstraintEditExpr(port->id);
                m_contextPinInitialEditExpr = editExpr;
                m_contextPinCurrentExpr = editExpr;
                std::snprintf(m_contextPinConstraintBuf, sizeof(m_contextPinConstraintBuf), "%s", editExpr.c_str());
                m_contextPinEdited = false;
                m_contextPinCurrentValid = port->constraint_expr_error.empty();
                m_pinMathSession.clear();
                m_isContextMenuInitialized = true;
            }

            if (const Resource* res = gameData.findResource(port->resource_key)) {
                float imageSize = ImGui::GetFontSize();
                ImGui::Image(
                    IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                    ImVec2(imageSize, imageSize));
                ImGui::SameLine();
                ImGui::Text("%s", res->name.c_str());
            } else {
                ImGui::Text("%s", port->resource_key.c_str());
            }

            ImGui::SameLine();
            ImGui::TextDisabled(m_graph->isInputPort(port->id) ? "(Input)" : "(Output)");

            // When opened on a 1:1 Subgraph Proxy Pin (or for a port inside a child subgraph),
            // show inner node provenance + quick "Go to Node" jump button (Subgraphs spec §5.4, S8)
            if (const Node* ownerNode = m_graph->getNode(port->node_id);
                ownerNode && ownerNode->subgraph_id != m_activeSubgraphId) {
                const std::string sgPath = m_graph->formatSubgraphPath(ownerNode->subgraph_id, " / ");
                const std::string locText = sgPath.empty()
                    ? ownerNode->name
                    : (sgPath + " / " + ownerNode->name);
                ImGui::TextDisabled("In: %s", locText.c_str());
                ImGui::SameLine();
                if (ImGui::SmallButton("Go to Node##pin_ctx_goto_node")) {
                    const uint64_t jumpNodeId = ownerNode->id;
                    commitActivePinConstraintEdit();
                    m_isContextMenuInitialized = false;
                    m_pinMathSession.clear();
                    m_contextPinProxyOrigin.reset();
                    ImGui::CloseCurrentPopup();
                    focusNode(jumpNodeId, /*zoomToFit=*/false);
                    ImGui::EndPopup();
                    ed::Resume();
                    return;
                }
            }

            ImGui::Separator();

            const std::string rateSuffix = m_graph->formatResourceRateSuffix(port->resource_key);
            const auto siSpec = resourceSiUnitSpec(gameData, port->resource_key);
            if (rateSuffix.empty()) {
                ImGui::TextUnformatted("Flow Rate Limit:");
            } else {
                ImGui::Text("Flow Rate Limit (%s):", rateSuffix.c_str());
            }

            const bool hugeGraph = m_graph->getNodes().size() >= 1000;

            MathInputConfig mcfg;
            mcfg.label = "##rate";
            mcfg.width = -FLT_MIN;
            mcfg.stored_formula = port->constraint_expr;
            mcfg.edit_formula = m_contextPinConstraintBuf;
            mcfg.stored_error = port->constraint_expr_error;
            mcfg.preview_unit_suffix = rateSuffix;
            mcfg.eval_options.si_unit = siSpec;
            mcfg.eval_options.allow_negative = false;
            mcfg.display_precision = m_graph->getDisplayPrecision();
            mcfg.allow_empty = true;
            mcfg.auto_focus = ImGui::IsWindowAppearing();
            mcfg.show_inline_preview = true;
            mcfg.always_edit_mode = true;
            mcfg.use_external_buffer = true;
            mcfg.external_buf = m_contextPinConstraintBuf;
            mcfg.external_buf_size = sizeof(m_contextPinConstraintBuf);

            MathInputResult mres = drawMathInput(m_pinMathSession, mcfg);
            if (mres.hovered && siSpec.has_value()) {
                ImGui::SetTooltip(
                    siSpec->family == numfmt::SiFamily::Power
                        ? "Accepts math & SI suffixes (e.g. 2 * 512 kW, 40 MW, 1.2 GW). Bare numbers use %s."
                        : "Accepts math & SI suffixes (e.g. 2 * 512 kJ, 40 MJ, 1.2 GJ). Bare numbers use %s.",
                    rateSuffix.c_str());
            }

            if (mres.text_changed) {
                m_contextPinCurrentValid = mres.valid;
                if (mres.valid && mres.current_text == m_contextPinInitialEditExpr) {
                    if (m_contextPinEdited && !hugeGraph) {
                        m_graph->setPortConstraintExpr(port->id, m_contextPinOriginalExpr, m_contextPinOriginalUnit);
                        runSolve(/*updateDebugTiming=*/false);
                    }
                    m_contextPinEdited = false;
                    m_contextPinCurrentExpr = m_contextPinInitialEditExpr;
                } else {
                    m_contextPinEdited = true;
                    if (mres.valid) {
                        m_contextPinCurrentExpr = mres.current_text;
                        // Only solve LIVE if graph is small
                        if (!hugeGraph) {
                            m_graph->setPortConstraintExpr(port->id, m_contextPinCurrentExpr, m_graph->getRateUnit());
                            runSolve(/*updateDebugTiming=*/false);
                        }
                    }
                }
            }

            if (mres.cancelled ||
                (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
                 ImGui::IsKeyPressed(ImGuiKey_Escape))) {
                if (m_contextPinEdited && !hugeGraph) {
                    m_graph->setPortConstraintExpr(port->id, m_contextPinOriginalExpr, m_contextPinOriginalUnit);
                    runSolve(/*updateDebugTiming=*/false);
                }
                m_contextPinEdited = false;
                m_contextPinCurrentExpr = m_contextPinOriginalExpr;
                m_pinMathSession.clear();
                ImGui::CloseCurrentPopup();
                m_isContextMenuInitialized = false;
            } else if (mres.committed) {
                if (mres.enter_pressed && mres.valid) {
                    if (m_contextPinEdited || mres.current_text != m_contextPinInitialEditExpr) {
                        m_contextPinEdited = true;
                        m_contextPinCurrentExpr = mres.current_text;
                        m_contextPinCurrentValid = true;
                    }
                }
                commitActivePinConstraintEdit();
                if (mres.enter_pressed) {
                    ImGui::CloseCurrentPopup();
                    m_isContextMenuInitialized = false;
                }
            }

            if (!port->constraint_expr_error.empty() && !m_contextPinEdited) {
                ImGui::PushTextWrapPos(240.0f);
                ImGui::TextColored(ImVec4(0.95f, 0.35f, 0.35f, 1.0f),
                                   "INVALID FORMULA: %s", port->constraint_expr_error.c_str());
                ImGui::PopTextWrapPos();
            }

            ImGui::Spacing();
            const ConstraintMode resolvedMode = m_solver->getResolvedConstraintMode(port->id);
            char autoLabel[64];
            if (port->constraint_mode == ConstraintMode::AUTO && resolvedMode != ConstraintMode::AUTO) {
                snprintf(autoLabel, sizeof(autoLabel), "Auto (%s)", constraintModeToString(resolvedMode));
            } else {
                snprintf(autoLabel, sizeof(autoLabel), "Auto");
            }

            ImGui::Text("Constraint Mode:");
            auto modeOption = [&](const char *label, const ConstraintMode mode) {
                const bool selected = (port->constraint_mode == mode);
                if (ImGui::RadioButton(label, selected) && !selected) {
                    if (hasPendingPinConstraintEdit()) {
                        const gamedata::RateUnit activeUnit = m_graph->getRateUnit();
                        executeCommand(std::make_unique<SetPortConstraintCommand>(
                            port->id, m_contextPinOriginalExpr, m_contextPinOriginalUnit,
                            m_contextPinCurrentExpr, activeUnit,
                            port->constraint_mode, mode));
                        m_contextPinOriginalExpr = m_contextPinCurrentExpr;
                        m_contextPinOriginalUnit = activeUnit;
                        m_contextPinInitialEditExpr = m_contextPinCurrentExpr;
                        m_contextPinEdited = false;
                        m_pinMathSession.edited = false;
                    } else {
                        executeCommand(std::make_unique<SetPortConstraintModeCommand>(
                            port->id, port->constraint_mode, mode));
                    }
                }
            };
            modeOption(autoLabel, ConstraintMode::AUTO);
            modeOption("Limit (Cap)", ConstraintMode::LIMIT);
            modeOption("Target (Pull)", ConstraintMode::TARGET);
            modeOption("Push (Force Downstream)", ConstraintMode::PUSH);

            ImGui::Separator();

            const std::string actualFlowStr = formatResourceValueWithUnit(*m_graph, port->resource_key, port->rate);
            ImGui::TextDisabled("Current Actual Flow:");
            ImGui::SameLine();
            {
                ScopedFont mathFontScope(FontRegistry::resolveMathFont());
                ImGui::TextDisabled("%s", actualFlowStr.c_str());
            }
            const double saturation = m_solver->getGoalSaturation(port->id);
            if (saturation >= 0.0) {
                {
                    ScopedFont mathFontScope(FontRegistry::resolveMathFont());
                    if (m_solver->isGoalBottlenecked(port->id)) {
                        ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.2f, 1.0f),
                                           "Goal Saturation: %.1f%% (Bottlenecked)", saturation * 100.0);
                    } else {
                        ImGui::TextColored(ImVec4(0.35f, 0.85f, 0.35f, 1.0f),
                                           "Goal Saturation: %.1f%%", saturation * 100.0);
                    }
                }
                if (m_solver->isGoalBottlenecked(port->id)) {
                    const auto& causes = m_solver->getPortBottleneckCauses(port->id);
                    const std::string causeSummary = formatBottleneckCausesSummary(*m_graph, causes);
                    if (!causeSummary.empty()) {
                        ImGui::PushTextWrapPos(240.0f);
                        ImGui::TextColored(theme::getActiveThemePalette().glyphLimitActive,
                                           "%s", causeSummary.c_str());
                        ImGui::PopTextWrapPos();
                    }
                    uint64_t primaryCauseNode = static_cast<uint64_t>(-1);
                    for (const auto& c : causes) {
                        if (c.node_id != static_cast<uint64_t>(-1)) {
                            primaryCauseNode = c.node_id;
                            break;
                        }
                    }
                    if (primaryCauseNode != static_cast<uint64_t>(-1) &&
                        ImGui::SmallButton("Go to Cause##pin_ctx_cause")) {
                        focusNode(primaryCauseNode, /*zoomToFit=*/false);
                        ImGui::CloseCurrentPopup();
                    }
                }
            }
            if (!m_graph->isInputPort(port->id)) {
                if (port->excess_rate > 1e-4) {
                    const std::string excessStr = formatResourceValueWithUnit(*m_graph, port->resource_key, port->excess_rate);
                    ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.2f, 1.0f),
                                       "Excess (Unconsumed): %s", excessStr.c_str());
                } else {
                    const std::string zeroExcessStr = formatResourceValueWithUnit(*m_graph, port->resource_key, 0.0);
                    ImGui::TextDisabled("Excess (Unconsumed): %s", zeroExcessStr.c_str());
                }
            }

            if (const Node* ownerNode = m_graph->getNode(port->node_id);
                ownerNode && !ownerNode->isVirtualTerminal() && !port->resource_key.empty()) {
                ImGui::Separator();
                const bool isInPort = m_graph->isInputPort(port->id);
                const char* termActionLbl = isInPort
                    ? "Create Connected Import"
                    : "Create Connected Export";
                if (ImGui::MenuItem(termActionLbl)) {
                    const ImVec2 ownerSz = resolveNodeSizeForBounds(*ownerNode, *m_graph);
                    const Vec2 targetPos{
                        isInPort ? (ownerNode->position.x - 120.0f) : (ownerNode->position.x + ownerSz.x + 120.0f),
                        ownerNode->position.y + ownerSz.y * 0.5f
                    };
                    const uint64_t srcPortId = port->id;
                    commitActivePinConstraintEdit();
                    m_isContextMenuInitialized = false;
                    m_pinMathSession.clear();
                    ImGui::CloseCurrentPopup();
                    createConnectedVirtualTerminal(srcPortId, targetPos);
                    ImGui::EndPopup();
                    ed::Resume();
                    return;
                }
            }


            if (m_contextPinProxyOrigin.has_value()) {
                ensureCanvasViewFresh();
                if (const SubgraphCardView* card = findCachedSubgraphCardView(m_contextPinProxyOrigin->subgraph_id)) {
                    const auto& pinVec = m_contextPinProxyOrigin->is_output ? card->output_pins : card->input_pins;
                    for (const ProxyPinView& pv : pinVec) {
                        if (pv.resource_key == m_contextPinProxyOrigin->resource_key &&
                            !pv.crossing_connection_ids.empty()) {
                            ImGui::Separator();
                            char discLbl[96];
                            std::snprintf(discLbl, sizeof(discLbl), "Disconnect Crossing Wires (%zu)",
                                          pv.crossing_connection_ids.size());
                            if (ImGui::MenuItem(discLbl)) {
                                auto cmd = std::make_unique<CompositeCommand>(
                                    "Disconnect Crossing Wires", CommandFlags{true, false});
                                for (uint64_t cid : pv.crossing_connection_ids) {
                                    if (const Connection* c = m_graph->getConnection(cid)) {
                                        cmd->addCommand(std::make_unique<RemoveConnectionCommand>(c->from_port, c->to_port));
                                    }
                                }
                                if (!cmd->isEmpty()) {
                                    commitActivePinConstraintEdit();
                                    m_isContextMenuInitialized = false;
                                    m_pinMathSession.clear();
                                    m_contextPinProxyOrigin.reset();
                                    executeCommand(std::move(cmd));
                                    ImGui::CloseCurrentPopup();
                                    ImGui::EndPopup();
                                    ed::Resume();
                                    return;
                                }
                            }
                            break;
                        }
                    }
                }
            }

            if (showDebug) {
                ImGui::Separator();
                ImGui::TextDisabled("Debug Info");
                ImGui::Text("Port ID: %" PRIu64, port->id);
                ImGui::Text("Node ID: %" PRIu64, port->node_id);
                ImGui::Text("Constraint Val: %f", port->user_constraint);
                ImGui::Text("Constraint Expr: %s (%s)",
                            port->constraint_expr.c_str(),
                            gamedata::rateUnitToString(port->constraint_expr_unit).c_str());
                ImGui::Text("Constraint Mode: %s (Resolved: %s)",
                            constraintModeToString(port->constraint_mode),
                            constraintModeToString(resolvedMode));
            }
        }
        ImGui::EndPopup();
    } else if (m_isContextMenuInitialized) {
        if (m_contextPinEdited && !m_contextPinCurrentValid) {
            if (m_graph->getNodes().size() < 1000) {
                m_graph->setPortConstraintExpr(IdUtils::fromPinId(m_contextPinId),
                                               m_contextPinOriginalExpr, m_contextPinOriginalUnit);
                runSolve(/*updateDebugTiming=*/false);
            }
        } else {
            commitActivePinConstraintEdit();
        }
        m_isContextMenuInitialized = false;
        m_pinMathSession.clear();
        m_contextPinProxyOrigin.reset();
    }

    if (ImGui::BeginPopup("Waypoint Context Menu")) {
        if (IdUtils::classifyLinkId(m_contextWaypointLinkId) == IdUtils::LinkIdKind::RealLink) {
            auto connection = m_graph->getConnection(IdUtils::fromLinkId(m_contextWaypointLinkId));
            if (connection && m_contextWaypointIndex >= 0 &&
                static_cast<size_t>(m_contextWaypointIndex) < connection->waypoints.size()) {
                const size_t wpIdx = static_cast<size_t>(m_contextWaypointIndex);
                if (const Resource* res = gameData.findResource(connection->resource_key)) {
                    ImGui::Image(
                        IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                        ImVec2(24, 24));
                    ImGui::SameLine();
                    ImGui::Text("%s Flow", res->name.c_str());
                } else {
                    ImGui::Text("%s Flow", connection->resource_key.c_str());
                }
                {
                    ScopedFont mf(FontRegistry::resolveMathFont());
                    const std::string linkRateText = formatLinkRateText(*connection);
                    ImGui::TextUnformatted(linkRateText.c_str());
                }
                ImGui::Separator();

                if (ImGui::MenuItem("Delete Waypoint")) {
                    executeCommand(std::make_unique<RemoveWaypointCommand>(
                        connection->id, wpIdx, connection->waypoints[wpIdx]));
                    ed::ClearSelectedWaypoint();
                }
                if (connection->waypoints.size() > 1 && ImGui::MenuItem("Clear All Waypoints")) {
                    executeCommand(std::make_unique<ClearWaypointsCommand>(
                        connection->id, connection->waypoints));
                    ed::ClearSelectedWaypoint();
                }
                ImGui::Separator();
                if (ImGui::MenuItem("Delete Link")) {
                    const uint64_t fromPort = connection->from_port;
                    const uint64_t toPort = connection->to_port;
                    executeCommand(std::make_unique<RemoveConnectionCommand>(fromPort, toPort));
                    ed::ClearSelectedWaypoint();
                }
            }
        } else if (IdUtils::classifyLinkId(m_contextWaypointLinkId) == IdUtils::LinkIdKind::VisualLink) {
            if (const CrossingWaypointKey* key = m_subgraphHandles.findVisualLink(IdUtils::fromVisualLinkId(m_contextWaypointLinkId))) {
                const VisualLinkView* vl = findCachedVisualLinkView(*key);
                const CrossingWaypointData* wpData = m_graph->getCrossingWaypoints(*key);
                if (vl && wpData && m_contextWaypointIndex >= 0 &&
                    static_cast<size_t>(m_contextWaypointIndex) < wpData->waypoints.size()) {
                    const size_t wpIdx = static_cast<size_t>(m_contextWaypointIndex);
                    if (const Resource* res = gameData.findResource(vl->resource_key)) {
                        ImGui::Image(IconCache::instance().getResourceIcon(m_iconPackageId, *res), ImVec2(24, 24));
                        ImGui::SameLine();
                        ImGui::Text("%s Flow", res->name.c_str());
                    } else {
                        ImGui::Text("%s Flow", vl->resource_key.c_str());
                    }
                    {
                        ScopedFont mf(FontRegistry::resolveMathFont());
                        const std::string rateStr = "Current Rate: " + formatResourceValueWithUnit(*m_graph, vl->resource_key, vl->total_rate);
                        ImGui::TextUnformatted(rateStr.c_str());
                    }
                    ImGui::Separator();

                    if (ImGui::MenuItem("Delete Waypoint")) {
                        const std::optional<CrossingWaypointData> oldData = *wpData;
                        const std::optional<CrossingWaypointData> newData = removeCrossingWaypointData(oldData, wpIdx);
                        executeCommand(std::make_unique<SetCrossingWaypointsCommand>(*key, oldData, newData));
                        ed::ClearSelectedWaypoint();
                    }
                    if (wpData->waypoints.size() > 1 && ImGui::MenuItem("Clear All Waypoints")) {
                        const std::optional<CrossingWaypointData> oldData = *wpData;
                        executeCommand(std::make_unique<SetCrossingWaypointsCommand>(*key, oldData, std::nullopt));
                        ed::ClearSelectedWaypoint();
                    }
                    ImGui::Separator();
                    char delLbl[64];
                    if (vl->connection_ids.size() > 1) {
                        std::snprintf(delLbl, sizeof(delLbl), "Delete All %zu Links", vl->connection_ids.size());
                    } else {
                        std::snprintf(delLbl, sizeof(delLbl), "Delete Link");
                    }
                    if (ImGui::MenuItem(delLbl)) {
                        if (auto cmd = buildDeleteVisualLinkCommand(*key, *vl)) {
                            executeCommand(std::move(cmd));
                            ed::ClearSelectedWaypoint();
                        }
                    }
                }
            }
        }
        ImGui::EndPopup();
    }

    if (ImGui::BeginPopup("Link Context Menu")) {
        if (IdUtils::classifyLinkId(m_contextLinkId) == IdUtils::LinkIdKind::RealLink) {
            auto connection = m_graph->getConnection(IdUtils::fromLinkId(m_contextLinkId));
            if (connection) {
                if (const Resource* res = gameData.findResource(connection->resource_key)) {
                    ImGui::Image(
                        IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                        ImVec2(24, 24));
                    ImGui::SameLine();
                    ImGui::Text("%s Flow", res->name.c_str());
                } else {
                    ImGui::Text("%s Flow", connection->resource_key.c_str());
                }
                ImGui::Separator();

                const std::string linkRateText = formatLinkRateText(*connection);
                {
                    ScopedFont mf(FontRegistry::resolveMathFont());
                    ImGui::TextUnformatted(linkRateText.c_str());
                }

                ImGui::Separator();

                if (ImGui::MenuItem("Add Waypoint Here")) {
                    const Vec2 wpPos{m_contextLinkCanvasPos.x, m_contextLinkCanvasPos.y};
                    if (wpPos.isFinite()) {
                        const size_t insertIdx = (m_contextLinkInsertIndex >= 0)
                            ? std::min(static_cast<size_t>(m_contextLinkInsertIndex), connection->waypoints.size())
                            : connection->waypoints.size();
                        executeCommand(std::make_unique<AddWaypointCommand>(connection->id, insertIdx, wpPos));
                        m_pendingSelectWaypoint = std::make_pair(m_contextLinkId, static_cast<int>(insertIdx));
                    }
                }
                if (!connection->waypoints.empty() && ImGui::MenuItem("Clear All Waypoints")) {
                    executeCommand(std::make_unique<ClearWaypointsCommand>(connection->id, connection->waypoints));
                    ed::ClearSelectedWaypoint();
                }

                ImGui::Separator();

                if (ImGui::MenuItem("Delete Link")) {
                    const uint64_t fromPort = connection->from_port;
                    const uint64_t toPort = connection->to_port;
                    executeCommand(std::make_unique<RemoveConnectionCommand>(fromPort, toPort));
                    connection = nullptr;
                }

                connection = m_graph->getConnection(IdUtils::fromLinkId(m_contextLinkId));
                if (showDebug && connection) {
                    ImGui::Separator();
                    ImGui::TextDisabled("Debug Info");
                    ImGui::Text("Link ID: %" PRIu64, connection->id);
                    ImGui::Text("From Port: %" PRIu64, connection->from_port);
                    ImGui::Text("To Port: %" PRIu64, connection->to_port);
                    ImGui::Text("Waypoints: %zu", connection->waypoints.size());
                }
            }
        } else if (IdUtils::classifyLinkId(m_contextLinkId) == IdUtils::LinkIdKind::VisualLink) {
            if (const CrossingWaypointKey* key = m_subgraphHandles.findVisualLink(IdUtils::fromVisualLinkId(m_contextLinkId))) {
                const VisualLinkView* vl = findCachedVisualLinkView(*key);
                if (vl) {
                    if (const Resource* res = gameData.findResource(vl->resource_key)) {
                        ImGui::Image(IconCache::instance().getResourceIcon(m_iconPackageId, *res), ImVec2(24, 24));
                        ImGui::SameLine();
                        ImGui::Text("%s Flow", res->name.c_str());
                    } else {
                        ImGui::Text("%s Flow", vl->resource_key.c_str());
                    }
                    if (vl->is_bundled()) {
                        ImGui::SameLine();
                        ImGui::TextDisabled("(%zu wires)", vl->connection_ids.size());
                    }
                    ImGui::Separator();
                    {
                        ScopedFont mf(FontRegistry::resolveMathFont());
                        const std::string rateStr = "Current Rate: " + formatResourceValueWithUnit(*m_graph, vl->resource_key, vl->total_rate);
                        ImGui::TextUnformatted(rateStr.c_str());
                    }
                    ImGui::Separator();

                    const CrossingWaypointData* wpData = m_graph->getCrossingWaypoints(*key);
                    if (ImGui::MenuItem("Add Waypoint Here")) {
                        const Vec2 wpPos{m_contextLinkCanvasPos.x, m_contextLinkCanvasPos.y};
                        if (wpPos.isFinite()) {
                            std::optional<CrossingWaypointData> oldData;
                            if (wpData) oldData = *wpData;
                            const size_t curCount = oldData.has_value() ? oldData->waypoints.size() : 0;
                            const size_t insertIdx = (m_contextLinkInsertIndex >= 0)
                                ? std::min(static_cast<size_t>(m_contextLinkInsertIndex), curCount)
                                : curCount;
                            const CrossingWaypointData newData = insertCrossingWaypointData(
                                oldData, insertIdx, wpPos, /*asLabelWaypoint=*/false);
                            executeCommand(std::make_unique<SetCrossingWaypointsCommand>(*key, oldData, newData));
                            m_pendingSelectWaypoint = std::make_pair(m_contextLinkId, static_cast<int>(insertIdx));
                        }
                    }
                    if (wpData && !wpData->waypoints.empty() && ImGui::MenuItem("Clear All Waypoints")) {
                        const std::optional<CrossingWaypointData> oldData = *wpData;
                        executeCommand(std::make_unique<SetCrossingWaypointsCommand>(*key, oldData, std::nullopt));
                        ed::ClearSelectedWaypoint();
                    }

                    ImGui::Separator();
                    if (vl->connection_ids.size() <= 1) {
                        if (ImGui::MenuItem("Delete Link")) {
                            if (auto cmd = buildDeleteVisualLinkCommand(*key, *vl)) {
                                executeCommand(std::move(cmd));
                                vl = nullptr;
                            }
                        }
                    } else {
                        char delAllLbl[64];
                        std::snprintf(delAllLbl, sizeof(delAllLbl), "Delete All %zu Links", vl->connection_ids.size());
                        if (ImGui::MenuItem(delAllLbl)) {
                            if (auto cmd = buildDeleteVisualLinkCommand(*key, *vl)) {
                                executeCommand(std::move(cmd));
                                vl = nullptr;
                            }
                        }
                        if (vl) {
                            ImGui::Separator();
                            ImGui::TextDisabled("Underlying Wires (%zu):", vl->connection_ids.size());
                            const std::vector<uint64_t> wireIds = vl->connection_ids;
                            for (uint64_t cid : wireIds) {
                                const Connection* c = m_graph->getConnection(cid);
                                if (!c) continue;
                                const Port* fp = m_graph->getPort(c->from_port);
                                const Port* tp = m_graph->getPort(c->to_port);
                                const Node* fn = fp ? m_graph->getNode(fp->node_id) : nullptr;
                                const Node* tn = tp ? m_graph->getNode(tp->node_id) : nullptr;
                                const std::string fromName = fn ? fn->name : ("Node #" + std::to_string(fp ? fp->node_id : 0));
                                const std::string toName = tn ? tn->name : ("Node #" + std::to_string(tp ? tp->node_id : 0));
                                const std::string rateStr = formatResourceValueWithUnit(*m_graph, c->resource_key, c->rate);

                                ImGui::PushID(static_cast<int>(cid));
                                ImGui::Text("%s -> %s", fromName.c_str(), toName.c_str());
                                ImGui::SameLine();
                                {
                                    ScopedFont mf(FontRegistry::resolveMathFont());
                                    ImGui::TextDisabled("(%s)", rateStr.c_str());
                                }
                                ImGui::SameLine();
                                if (ImGui::SmallButton("Disconnect")) {
                                    executeCommand(std::make_unique<RemoveConnectionCommand>(c->from_port, c->to_port));
                                    ImGui::PopID();
                                    break;
                                }
                                uint64_t jumpTarget = static_cast<uint64_t>(-1);
                                if (fn && fn->subgraph_id != m_activeSubgraphId) {
                                    jumpTarget = fn->id;
                                } else if (tn && tn->subgraph_id != m_activeSubgraphId) {
                                    jumpTarget = tn->id;
                                }
                                if (jumpTarget != static_cast<uint64_t>(-1)) {
                                    ImGui::SameLine();
                                    if (ImGui::SmallButton("Jump")) {
                                        ImGui::PopID();
                                        ImGui::CloseCurrentPopup();
                                        focusNode(jumpTarget, /*zoomToFit=*/false);
                                        break;
                                    }
                                }
                                ImGui::PopID();
                            }
                        }
                    }
                }
            }
        }
        ImGui::EndPopup();
    }

    drawProxyPinMultiPortPopover();
    drawSubgraphPortChooserPopup();
    drawRenameSubgraphPopup();
    drawRecipePickerPopup();
    ed::Resume();
}

void FactoryNodeEditor::drawMoveToSubgraphMenuItems(
    const std::vector<uint64_t>& nodeIds,
    const std::vector<uint64_t>& subgraphIds) {
    if (!m_graph || (nodeIds.empty() && subgraphIds.empty())) return;

    // 1. "Move to Parent (<ParentName>)" when inside a non-Root subgraph (Subgraphs spec §6.2, S10)
    if (m_activeSubgraphId != kRootSubgraphId) {
        if (const Subgraph* curSg = m_graph->getSubgraph(m_activeSubgraphId)) {
            const uint64_t parentId = curSg->parent_id;
            std::string parentName = "Root";
            if (parentId != kRootSubgraphId) {
                if (const Subgraph* pSg = m_graph->getSubgraph(parentId)) {
                    parentName = pSg->name.empty() ? ("Subgraph " + std::to_string(parentId)) : pSg->name;
                }
            }
            const std::string lbl = "Move to Parent (" + parentName + ")";
            if (ImGui::MenuItem(lbl.c_str())) {
                moveItemsToSubgraph(parentId, nodeIds, subgraphIds);
                return;
            }
        }
    }

    // 2. "Move to Subgraph >" indented hierarchy submenu excluding active scope, selected subgraphs & descendants
    auto isTargetAllowed = [&](uint64_t candidateSgId) -> bool {
        if (candidateSgId == m_activeSubgraphId) return false;
        for (uint64_t selSg : subgraphIds) {
            if (candidateSgId == selSg || m_graph->isSubgraphDescendantOf(candidateSgId, selSg)) {
                return false;
            }
        }
        return true;
    };

    struct TargetEntry {
        uint64_t id = kRootSubgraphId;
        std::string label;
        bool selectable = false;
    };
    std::vector<TargetEntry> targets;
    if (m_activeSubgraphId != kRootSubgraphId) {
        targets.push_back(TargetEntry{kRootSubgraphId, "Root", true});
    }

    std::function<void(uint64_t, int)> collectTree = [&](uint64_t parentId, int depth) {
        std::vector<uint64_t> children = m_graph->getDirectChildSubgraphs(parentId);
        std::sort(children.begin(), children.end(), [&](uint64_t a, uint64_t b) {
            const Subgraph* sa = m_graph->getSubgraph(a);
            const Subgraph* sb = m_graph->getSubgraph(b);
            const std::string na = sa ? sa->name : "";
            const std::string nb = sb ? sb->name : "";
            if (na != nb) return naturalLess(na, nb);
            return a < b;
        });
        for (uint64_t cid : children) {
            const Subgraph* sg = m_graph->getSubgraph(cid);
            if (!sg) continue;
            // Skip entire subtree of any selected subgraph (moving a subgraph into itself or descendant is cyclic)
            bool isSelectedOrDesc = false;
            for (uint64_t selSg : subgraphIds) {
                if (cid == selSg || m_graph->isSubgraphDescendantOf(cid, selSg)) {
                    isSelectedOrDesc = true;
                    break;
                }
            }
            if (isSelectedOrDesc) continue;

            std::string indent(static_cast<size_t>(depth) * 2u, ' ');
            const std::string dispName = sg->name.empty() ? ("Subgraph " + std::to_string(cid)) : sg->name;
            targets.push_back(TargetEntry{cid, indent + dispName, isTargetAllowed(cid)});
            collectTree(cid, depth + 1);
        }
    };
    collectTree(kRootSubgraphId, (m_activeSubgraphId != kRootSubgraphId) ? 1 : 0);

    bool hasAnySelectable = false;
    for (const auto& t : targets) {
        if (t.selectable) {
            hasAnySelectable = true;
            break;
        }
    }
    if (hasAnySelectable && ImGui::BeginMenu("Move to Subgraph")) {
        for (const auto& t : targets) {
            ImGui::PushID(static_cast<int>(t.id));
            if (t.selectable) {
                if (ImGui::MenuItem(t.label.c_str())) {
                    moveItemsToSubgraph(t.id, nodeIds, subgraphIds);
                    ImGui::PopID();
                    break;
                }
            } else {
                ImGui::BeginDisabled(true);
                ImGui::MenuItem((t.label + " (current)").c_str());
                ImGui::EndDisabled();
            }
            ImGui::PopID();
        }
        ImGui::EndMenu();
    }
}

void FactoryNodeEditor::drawProxyPinMultiPortPopover() {
    if (m_openProxyPinPopoverDeferred) {
        m_openProxyPinPopoverDeferred = false;
        ImGui::SetNextWindowPos(m_proxyPinPopoverPos, ImGuiCond_Appearing);
        ImGui::OpenPopup("##ProxyPinPopover");
    }

    if (!ImGui::BeginPopup("##ProxyPinPopover")) {
        if (m_proxyPinPopoverOpen) {
            m_proxyPinPopoverOpen = false;
            m_proxyPinMathSessions.clear();
            m_proxyPinEditBuffers.clear();
        }
        return;
    }
    m_proxyPinPopoverOpen = true;

    ensureCanvasViewFresh();
    const Subgraph* sg = m_graph->getSubgraph(m_contextProxyPinKey.subgraph_id);
    const SubgraphCardView* card = sg ? findCachedSubgraphCardView(sg->id) : nullptr;
    const ProxyPinView* pinView = nullptr;
    if (card) {
        const auto& vec = m_contextProxyPinKey.is_output ? card->output_pins : card->input_pins;
        for (const ProxyPinView& pv : vec) {
            if (pv.resource_key == m_contextProxyPinKey.resource_key) {
                pinView = &pv;
                break;
            }
        }
    }
    if (!sg || !pinView || pinView->underlying_port_ids.empty()) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }

    const auto& gameData = m_graph->getGameData();
    const float iconSz = ImGui::GetFontSize();
    if (const Resource* res = gameData.findResource(pinView->resource_key)) {
        ImGui::Image(IconCache::instance().getResourceIcon(m_iconPackageId, *res), ImVec2(iconSz, iconSz));
        ImGui::SameLine();
        ImGui::Text("%s", res->name.c_str());
    } else {
        ImGui::Text("%s", pinView->resource_key.c_str());
    }
    ImGui::SameLine();
    ImGui::TextDisabled("(%s · %zu ports in %s)",
                        pinView->is_output ? "Output" : "Input",
                        pinView->underlying_port_ids.size(),
                        sg->name.c_str());
    ImGui::Separator();

    const std::string rateSuffix = m_graph->formatResourceRateSuffix(pinView->resource_key);
    const auto siSpec = resourceSiUnitSpec(gameData, pinView->resource_key);
    const std::vector<uint64_t> portIds = pinView->underlying_port_ids;
    const std::vector<uint64_t> crossingIds = pinView->crossing_connection_ids;

    if (ImGui::BeginTable("##proxy_pin_ports_tbl", 4,
                          ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg | ImGuiTableFlags_PadOuterX)) {
        ImGui::TableSetupColumn("Node", ImGuiTableColumnFlags_WidthFixed, 170.0f);
        ImGui::TableSetupColumn("Rate", ImGuiTableColumnFlags_WidthFixed, 82.0f);
        ImGui::TableSetupColumn("Constraint", ImGuiTableColumnFlags_WidthFixed, 185.0f);
        ImGui::TableSetupColumn("Go", ImGuiTableColumnFlags_WidthFixed, 44.0f);
        ImGui::TableHeadersRow();

        for (uint64_t pid : portIds) {
            const Port* port = m_graph->getPort(pid);
            const Node* owner = port ? m_graph->getNode(port->node_id) : nullptr;
            if (!port || !owner) continue;

            ImGui::TableNextRow();
            ImGui::PushID(static_cast<int>(pid));

            // Col 0: Node Name + relative path
            ImGui::TableSetColumnIndex(0);
            const std::string sgPath = m_graph->formatSubgraphPath(owner->subgraph_id, " / ");
            ImGui::TextUnformatted(owner->name.c_str());
            if (ImGui::IsItemHovered() && !sgPath.empty()) {
                ImGui::SetTooltip("%s / %s", sgPath.c_str(), owner->name.c_str());
            }

            // Col 1: Current Rate
            ImGui::TableSetColumnIndex(1);
            {
                ScopedFont mf(FontRegistry::resolveMathFont());
                const std::string rStr = formatResourceValueWithUnit(*m_graph, port->resource_key, port->rate);
                ImGui::TextUnformatted(rStr.c_str());
            }

            // Col 2: Inline MathInput + compact Mode cycle/combo
            ImGui::TableSetColumnIndex(2);
            auto& session = m_proxyPinMathSessions[pid];
            auto& editBuf = m_proxyPinEditBuffers[pid];
            if (!session.edited) {
                editBuf = m_graph->getPortConstraintEditExpr(pid);
            }
            char tmpBuf[128];
            std::snprintf(tmpBuf, sizeof(tmpBuf), "%s", editBuf.c_str());

            MathInputConfig mcfg;
            mcfg.label = "##proxy_rate";
            mcfg.width = 112.0f;
            mcfg.stored_formula = port->constraint_expr;
            mcfg.edit_formula = editBuf;
            mcfg.stored_error = port->constraint_expr_error;
            mcfg.preview_unit_suffix = rateSuffix;
            mcfg.eval_options.si_unit = siSpec;
            mcfg.eval_options.allow_negative = false;
            mcfg.display_precision = m_graph->getDisplayPrecision();
            mcfg.allow_empty = true;
            mcfg.show_inline_preview = true;
            mcfg.always_edit_mode = true;
            mcfg.use_external_buffer = true;
            mcfg.external_buf = tmpBuf;
            mcfg.external_buf_size = sizeof(tmpBuf);

            MathInputResult mres = drawMathInput(session, mcfg);
            if (mres.text_changed) {
                editBuf = tmpBuf;
            }
            if (mres.cancelled) {
                editBuf = m_graph->getPortConstraintEditExpr(pid);
                session.clear();
            } else if (mres.committed) {
                if (mres.valid) {
                    const std::string newExpr = mres.current_text;
                    const std::string initialEditExpr = m_graph->getPortConstraintEditExpr(pid);
                    if (newExpr != initialEditExpr) {
                        const gamedata::RateUnit activeUnit = m_graph->getRateUnit();
                        executeCommand(std::make_unique<SetPortConstraintCommand>(
                            pid, port->constraint_expr, port->constraint_expr_unit, newExpr, activeUnit));
                    }
                    editBuf = m_graph->getPortConstraintEditExpr(pid);
                    session.clear();
                } else {
                    editBuf = m_graph->getPortConstraintEditExpr(pid);
                    session.clear();
                }
            }

            // Re-fetch port after possible command execution
            port = m_graph->getPort(pid);
            if (port) {
                ImGui::SameLine(0.0f, 4.0f);
                ImGui::SetNextItemWidth(64.0f);
                const char* modeShort = "Auto";
                switch (port->constraint_mode) {
                    case ConstraintMode::AUTO:   modeShort = "Auto"; break;
                    case ConstraintMode::LIMIT:  modeShort = "Limit"; break;
                    case ConstraintMode::TARGET: modeShort = "Target"; break;
                    case ConstraintMode::PUSH:   modeShort = "Push"; break;
                }
                if (ImGui::BeginCombo("##mode", modeShort, ImGuiComboFlags_NoArrowButton)) {
                    auto modeItem = [&](const char* lbl, ConstraintMode m) {
                        const bool sel = (port->constraint_mode == m);
                        if (ImGui::Selectable(lbl, sel) && !sel) {
                            executeCommand(std::make_unique<SetPortConstraintModeCommand>(
                                pid, port->constraint_mode, m));
                        }
                    };
                    modeItem("Auto", ConstraintMode::AUTO);
                    modeItem("Limit", ConstraintMode::LIMIT);
                    modeItem("Target", ConstraintMode::TARGET);
                    modeItem("Push", ConstraintMode::PUSH);
                    ImGui::EndCombo();
                }
            }

            // Col 3: Jump button
            ImGui::TableSetColumnIndex(3);
            if (ImGui::SmallButton("Go")) {
                const uint64_t jumpNodeId = owner->id;
                ImGui::PopID();
                ImGui::CloseCurrentPopup();
                focusNode(jumpNodeId, /*zoomToFit=*/false);
                ImGui::EndTable();
                ImGui::EndPopup();
                return;
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("Jump to %s", owner->name.c_str());
            }

            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    if (!crossingIds.empty()) {
        ImGui::Separator();
        char discLbl[96];
        std::snprintf(discLbl, sizeof(discLbl), "Disconnect Crossing Wires (%zu)", crossingIds.size());
        if (ImGui::MenuItem(discLbl)) {
            auto cmd = std::make_unique<CompositeCommand>("Disconnect Crossing Wires", CommandFlags{true, false});
            for (uint64_t cid : crossingIds) {
                if (const Connection* c = m_graph->getConnection(cid)) {
                    cmd->addCommand(std::make_unique<RemoveConnectionCommand>(c->from_port, c->to_port));
                }
            }
            if (!cmd->isEmpty()) {
                executeCommand(std::move(cmd));
                ImGui::CloseCurrentPopup();
            }
        }
    }

    if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
        !ImGui::IsAnyItemActive() &&
        ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        ImGui::CloseCurrentPopup();
    }

    ImGui::EndPopup();
}

void FactoryNodeEditor::drawSubgraphPortChooserPopup() {
    if (m_portChooser.shouldOpen) {
        m_portChooser.shouldOpen = false;
        ImGui::SetNextWindowPos(m_portChooser.anchorScreenPos, ImGuiCond_Appearing);
        ImGui::OpenPopup("##SubgraphPortChooser");
    }

    if (!ImGui::BeginPopup("##SubgraphPortChooser")) {
        m_portChooser.open = false;
        return;
    }
    m_portChooser.open = true;

    const Subgraph* targetSg = m_graph->getSubgraph(m_portChooser.targetSubgraphId);
    if (!targetSg || m_portChooser.resourceKey.empty()) {
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }

    const uint64_t excludePort =
        (m_portChooser.mode == PortChooserMode::SingleTarget)
            ? m_portChooser.fixedPortId
            : ((m_portChooser.mode == PortChooserMode::DualSubgraph && m_portChooser.dualStep == 1)
                   ? m_portChooser.chosenOutPortId
                   : static_cast<uint64_t>(-1));

    const auto allCandidates = collectCompatibleInnerPorts(
        *m_graph, m_portChooser.targetSubgraphId, m_portChooser.resourceKey,
        m_portChooser.wantInput, excludePort);

    if (allCandidates.empty()) {
        ImGui::TextDisabled("No compatible inner ports available.");
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
        return;
    }

    const auto& gameData = m_graph->getGameData();
    const float fontSize = ImGui::GetFontSize();
    const std::string resName = getResourceDisplayName(gameData, m_portChooser.resourceKey);

    if (const Resource* res = gameData.findResource(m_portChooser.resourceKey)) {
        ImGui::Image(IconCache::instance().getResourceIcon(m_iconPackageId, *res), ImVec2(fontSize, fontSize));
        ImGui::SameLine();
    }
    if (m_portChooser.mode == PortChooserMode::DualSubgraph) {
        ImGui::Text("Step %d/2: %s %s %s",
                    m_portChooser.dualStep + 1,
                    m_portChooser.wantInput ? "Connect" : "Pick",
                    resName.c_str(),
                    m_portChooser.wantInput ? ("into " + targetSg->name).c_str()
                                            : ("from " + targetSg->name).c_str());
    } else {
        ImGui::Text("Connect %s %s %s",
                    resName.c_str(),
                    m_portChooser.wantInput ? "into" : "from",
                    targetSg->name.c_str());
    }
    ImGui::Separator();

    // Optional search filter box shown automatically when > 8 candidate ports (§5.3)
    const bool showSearch = allCandidates.size() > 8;
    if (showSearch) {
        if (m_portChooser.focusSearchNextFrame) {
            ImGui::SetKeyboardFocusHere();
            m_portChooser.focusSearchNextFrame = false;
        }
        ImGui::SetNextItemWidth(280.0f);
        ImGui::InputTextWithHint("##chooser_filter", "Filter ports...",
                                 m_portChooser.searchBuf, sizeof(m_portChooser.searchBuf));
        ImGui::Separator();
    }

    std::string filterLower;
    if (m_portChooser.searchBuf[0] != '\0') {
        filterLower = gamedata::RecipeSearchIndex::toAsciiLower(m_portChooser.searchBuf);
    }

    std::vector<const CompatibleInnerPort*> filtered;
    filtered.reserve(allCandidates.size());
    std::vector<uint64_t> unwiredConnectablePortIds;
    for (const CompatibleInnerPort& c : allCandidates) {
        if (!filterLower.empty()) {
            const std::string hay = gamedata::RecipeSearchIndex::toAsciiLower(
                c.relative_path.empty() ? c.node_name : (c.relative_path + " / " + c.node_name));
            if (hay.find(filterLower) == std::string::npos) {
                continue;
            }
        }
        filtered.push_back(&c);
        if (c.is_unwired && !c.already_connected_to_exclude) {
            unwiredConnectablePortIds.push_back(c.port_id);
        }
    }

    // Helper to detect if a port ID belongs to a virtual terminal stub node
    auto resolveStubNodeForPort = [&](uint64_t portId) -> std::optional<uint64_t> {
        const Port* p = m_graph->getPort(portId);
        const Node* n = p ? m_graph->getNode(p->node_id) : nullptr;
        if (n && n->isVirtualTerminal()) {
            return n->id;
        }
        return std::nullopt;
    };

    auto collectStubInternalPeerPorts = [&](uint64_t stubNodeId) -> std::vector<uint64_t> {
        std::vector<uint64_t> peers;
        const Node* n = m_graph->getNode(stubNodeId);
        if (!n || !n->isVirtualTerminal()) return peers;
        const bool isSource = (n->kind == NodeKind::ResourceSource);
        const auto& pids = isSource ? n->output_ports : n->input_ports;
        if (pids.empty()) return peers;
        const uint64_t stubPid = pids.front();
        for (const Connection* c : m_graph->getConnectionsForPort(stubPid)) {
            if (!c || c->state == WireState::INVALID) continue;
            peers.push_back(isSource ? c->to_port : c->from_port);
        }
        std::sort(peers.begin(), peers.end());
        peers.erase(std::unique(peers.begin(), peers.end()), peers.end());
        return peers;
    };

    // Helper to execute chosen port(s) according to chooser mode
    auto commitChosenPorts = [&](const std::vector<uint64_t>& chosenPortIds) {
        if (chosenPortIds.empty()) return;
        switch (m_portChooser.mode) {
            case PortChooserMode::SingleTarget: {
                if (chosenPortIds.size() == 1) {
                    const uint64_t pid = chosenPortIds[0];
                    const auto chosenStub = resolveStubNodeForPort(pid);
                    const auto fixedStub = resolveStubNodeForPort(m_portChooser.fixedPortId);
                    if (chosenStub.has_value() && fixedStub.has_value()) {
                        const uint64_t expStub = m_portChooser.fixedIsInput ? *chosenStub : *fixedStub;
                        const uint64_t impStub = m_portChooser.fixedIsInput ? *fixedStub : *chosenStub;
                        executeCommand(ReplaceVirtualStubCommand::forStubPair(expStub, impStub));
                    } else if (chosenStub.has_value()) {
                        executeCommand(std::make_unique<ReplaceVirtualStubCommand>(
                            *chosenStub, m_portChooser.fixedPortId));
                    } else if (fixedStub.has_value()) {
                        executeCommand(std::make_unique<ReplaceVirtualStubCommand>(
                            *fixedStub, pid));
                    } else {
                        const uint64_t fromP = m_portChooser.fixedIsInput ? pid : m_portChooser.fixedPortId;
                        const uint64_t toP = m_portChooser.fixedIsInput ? m_portChooser.fixedPortId : pid;
                        if (m_graph->isValidConnection(fromP, toP) && !m_graph->connectionExists(fromP, toP)) {
                            executeCommand(std::make_unique<AddConnectionCommand>(fromP, toP));
                        }
                    }
                } else {
                    auto cmd = std::make_unique<CompositeCommand>(
                        "Connect " + std::to_string(chosenPortIds.size()) + " ports", CommandFlags{true, false});
                    for (uint64_t pid : chosenPortIds) {
                        const uint64_t fromP = m_portChooser.fixedIsInput ? pid : m_portChooser.fixedPortId;
                        const uint64_t toP = m_portChooser.fixedIsInput ? m_portChooser.fixedPortId : pid;
                        if (m_graph->isValidConnection(fromP, toP) && !m_graph->connectionExists(fromP, toP)) {
                            cmd->addCommand(std::make_unique<AddConnectionCommand>(fromP, toP));
                        }
                    }
                    if (!cmd->isEmpty()) {
                        executeCommand(std::move(cmd));
                    }
                }
                ImGui::CloseCurrentPopup();
                break;
            }
            case PortChooserMode::DualSubgraph: {
                if (m_portChooser.dualStep == 0) {
                    // Advance to step 2 (pick input port(s) in inSubgraphId)
                    m_portChooser.chosenOutPortId = chosenPortIds[0];
                    m_portChooser.dualStep = 1;
                    m_portChooser.targetSubgraphId = m_portChooser.inSubgraphId;
                    m_portChooser.wantInput = true;
                    m_portChooser.searchBuf[0] = '\0';
                    m_portChooser.highlightRow = 0;
                    m_portChooser.focusSearchNextFrame = true;
                } else {
                    if (chosenPortIds.size() == 1) {
                        const uint64_t fromP = m_portChooser.chosenOutPortId;
                        const uint64_t toP = chosenPortIds[0];
                        const auto outStub = resolveStubNodeForPort(fromP);
                        const auto inStub = resolveStubNodeForPort(toP);
                        if (outStub.has_value() && inStub.has_value()) {
                            executeCommand(ReplaceVirtualStubCommand::forStubPair(*outStub, *inStub));
                        } else if (outStub.has_value()) {
                            executeCommand(std::make_unique<ReplaceVirtualStubCommand>(*outStub, toP));
                        } else if (inStub.has_value()) {
                            executeCommand(std::make_unique<ReplaceVirtualStubCommand>(*inStub, fromP));
                        } else if (m_graph->isValidConnection(fromP, toP) && !m_graph->connectionExists(fromP, toP)) {
                            executeCommand(std::make_unique<AddConnectionCommand>(fromP, toP));
                        }
                    } else {
                        auto cmd = std::make_unique<CompositeCommand>(
                            "Connect " + std::to_string(chosenPortIds.size()) + " ports", CommandFlags{true, false});
                        for (uint64_t pid : chosenPortIds) {
                            if (m_graph->isValidConnection(m_portChooser.chosenOutPortId, pid) &&
                                !m_graph->connectionExists(m_portChooser.chosenOutPortId, pid)) {
                                cmd->addCommand(std::make_unique<AddConnectionCommand>(m_portChooser.chosenOutPortId, pid));
                            }
                        }
                        if (!cmd->isEmpty()) {
                            executeCommand(std::move(cmd));
                        }
                    }
                    ImGui::CloseCurrentPopup();
                }
                break;
            }
            case PortChooserMode::CreateRecipeNode: {
                if (chosenPortIds.size() == 1) {
                    if (const auto stubId = resolveStubNodeForPort(chosenPortIds[0]); stubId.has_value()) {
                        const std::vector<uint64_t> peers = collectStubInternalPeerPorts(*stubId);
                        auto cmd = std::make_unique<CompositeCommand>(
                            "Add Node & Replace Stub", CommandFlags{true, true});
                        cmd->addCommand(std::make_unique<RemoveNodeCommand>(*stubId));
                        const uint64_t primary = peers.empty() ? static_cast<uint64_t>(-1) : peers.front();
                        std::vector<uint64_t> extra;
                        if (peers.size() > 1) {
                            extra.assign(peers.begin() + 1, peers.end());
                        }
                        cmd->addCommand(std::make_unique<AddNodeCommand>(
                            m_portChooser.pendingRecipeName,
                            m_portChooser.pendingRecipeId,
                            primary,
                            m_portChooser.pendingNodeCanvasPos,
                            m_portChooser.pendingMachineId,
                            m_activeSubgraphId,
                            std::move(extra)));
                        executeCommand(std::move(cmd));
                        ImGui::CloseCurrentPopup();
                        break;
                    }
                }
                const uint64_t primary = chosenPortIds.front();
                std::vector<uint64_t> extra(chosenPortIds.begin() + 1, chosenPortIds.end());
                executeCommand(std::make_unique<AddNodeCommand>(
                    m_portChooser.pendingRecipeName,
                    m_portChooser.pendingRecipeId,
                    primary,
                    m_portChooser.pendingNodeCanvasPos,
                    m_portChooser.pendingMachineId,
                    m_activeSubgraphId,
                    std::move(extra)));
                ImGui::CloseCurrentPopup();
                break;
            }
            case PortChooserMode::CreateVirtualTerminal: {
                if (chosenPortIds.size() == 1) {
                    if (const auto stubId = resolveStubNodeForPort(chosenPortIds[0]); stubId.has_value()) {
                        if (const Node* stubN = m_graph->getNode(*stubId)) {
                            const Vec2 curPos = stubN->position.isFinite() ? stubN->position : Vec2{0.0f, 0.0f};
                            executeCommand(std::make_unique<SetSubgraphMembershipCommand>(
                                m_activeSubgraphId,
                                std::vector<uint64_t>{stubN->id},
                                std::vector<uint64_t>{},
                                Vec2{m_portChooser.pendingNodeCanvasPos.x - curPos.x,
                                     m_portChooser.pendingNodeCanvasPos.y - curPos.y}));
                        }
                        ImGui::CloseCurrentPopup();
                        break;
                    }
                }
                createConnectedVirtualTerminalForPorts(
                    m_portChooser.pendingTerminalKind,
                    m_portChooser.resourceKey,
                    chosenPortIds,
                    m_portChooser.pendingNodeCanvasPos,
                    /*openRatePopover=*/true);
                ImGui::CloseCurrentPopup();
                break;
            }
        }
    };

    // Keyboard navigation: Up / Down / Enter / Esc (§5.3)
    const int rowCount = static_cast<int>(filtered.size());
    if (rowCount > 0) {
        m_portChooser.highlightRow = std::clamp(m_portChooser.highlightRow, 0, rowCount - 1);
        if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows)) {
            if (ImGui::IsKeyPressed(ImGuiKey_DownArrow)) {
                for (int step = 1; step <= rowCount; ++step) {
                    const int idx = (m_portChooser.highlightRow + step) % rowCount;
                    if (!filtered[static_cast<size_t>(idx)]->already_connected_to_exclude) {
                        m_portChooser.highlightRow = idx;
                        break;
                    }
                }
            } else if (ImGui::IsKeyPressed(ImGuiKey_UpArrow)) {
                for (int step = 1; step <= rowCount; ++step) {
                    const int idx = (m_portChooser.highlightRow - step + rowCount) % rowCount;
                    if (!filtered[static_cast<size_t>(idx)]->already_connected_to_exclude) {
                        m_portChooser.highlightRow = idx;
                        break;
                    }
                }
            } else if (ImGui::IsKeyPressed(ImGuiKey_Enter) || ImGui::IsKeyPressed(ImGuiKey_KeypadEnter)) {
                const CompatibleInnerPort* sel = filtered[static_cast<size_t>(m_portChooser.highlightRow)];
                if (sel && !sel->already_connected_to_exclude) {
                    commitChosenPorts({sel->port_id});
                }
            } else if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
                ImGui::CloseCurrentPopup();
            }
        }
    } else if (ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
               ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        ImGui::CloseCurrentPopup();
    }

    // Scrollable candidate list
    const float listMaxH = std::min(280.0f, std::max(40.0f, static_cast<float>(filtered.size()) * (ImGui::GetFrameHeight() + 2.0f) + 8.0f));
    if (ImGui::BeginChild("##port_chooser_list", ImVec2(320.0f, listMaxH), false)) {
        if (filtered.empty()) {
            ImGui::TextDisabled("No matching ports.");
        }
        for (int i = 0; i < rowCount; ++i) {
            const CompatibleInnerPort& c = *filtered[static_cast<size_t>(i)];
            const Node* n = m_graph->getNode(c.node_id);
            const bool isDisabled = c.already_connected_to_exclude;
            const bool isHighlighted = (i == m_portChooser.highlightRow && !isDisabled);

            ImGui::PushID(static_cast<int>(c.port_id));
            ImGui::BeginDisabled(isDisabled);

            // Row selectable
            const std::string displayTitle = c.relative_path.empty()
                ? c.node_name
                : (c.relative_path + " / " + c.node_name);
            const std::string rightTag = isDisabled
                ? "(Connected)"
                : (c.is_virtual_stub
                       ? ("Replace Stub (" + std::to_string(c.stub_peer_count) + ")")
                       : (c.is_unwired
                              ? "Unwired"
                              : formatResourceValueWithUnit(*m_graph, m_portChooser.resourceKey, c.current_rate)));

            const float rowH = std::max(ImGui::GetFrameHeight(), fontSize + 4.0f);
            if (ImGui::Selectable("##row", isHighlighted, ImGuiSelectableFlags_DontClosePopups, ImVec2(0.0f, rowH))) {
                m_portChooser.highlightRow = i;
                commitChosenPorts({c.port_id});
            }
            if (ImGui::IsItemHovered() && !isDisabled) {
                m_portChooser.highlightRow = i;
            }

            // Draw icon + name + right badge via draw list inside the selectable rect (no SetCursorPos side effects)
            const ImVec2 rMin = ImGui::GetItemRectMin();
            const ImVec2 rMax = ImGui::GetItemRectMax();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            const float midY = (rMin.y + rMax.y) * 0.5f;
            float curX = rMin.x + 4.0f;
            const ImU32 iconTint = isDisabled ? IM_COL32(255, 255, 255, 110) : IM_COL32(255, 255, 255, 255);
            if (n) {
                if (n->isVirtualTerminal()) {
                    if (const Resource* res = gameData.findResource(n->virtual_resource_key)) {
                        dl->AddImage(IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                                     ImVec2(curX, midY - fontSize * 0.5f),
                                     ImVec2(curX + fontSize, midY + fontSize * 0.5f),
                                     ImVec2(0, 0), ImVec2(1, 1), iconTint);
                        curX += fontSize + 5.0f;
                    }
                } else if (const Machine* mach = gameData.findMachine(n->machine_key)) {
                    const std::string variantId = resolveNodeMachineVariantIconId(*m_graph, *n);
                    ImTextureID tex = variantId.empty()
                        ? IconCache::instance().getMachineIcon(m_iconPackageId, *mach)
                        : IconCache::instance().getMachineIcon(m_iconPackageId, *mach, variantId);
                    dl->AddImage(tex,
                                 ImVec2(curX, midY - fontSize * 0.5f),
                                 ImVec2(curX + fontSize, midY + fontSize * 0.5f),
                                 ImVec2(0, 0), ImVec2(1, 1), iconTint);
                    curX += fontSize + 5.0f;
                }
            }

            const ImVec2 rightSz = ImGui::CalcTextSize(rightTag.c_str());
            const float rightX = std::max(curX + 6.0f, rMax.x - rightSz.x - 6.0f);
            const ImU32 nameCol = isDisabled ? ImGui::GetColorU32(ImGuiCol_TextDisabled)
                                             : ImGui::GetColorU32(ImGuiCol_Text);
            const ImVec2 nameSz = ImGui::CalcTextSize(displayTitle.c_str());
            dl->PushClipRect(ImVec2(curX, rMin.y), ImVec2(std::max(curX, rightX - 6.0f), rMax.y), true);
            dl->AddText(ImVec2(curX, midY - nameSz.y * 0.5f), nameCol, displayTitle.c_str());
            dl->PopClipRect();

            ImU32 badgeCol = ImGui::GetColorU32(ImGuiCol_TextDisabled);
            if (!isDisabled && c.is_virtual_stub) {
                const auto& pal = theme::getActiveThemePalette();
                badgeCol = ImGui::ColorConvertFloat4ToU32(
                    m_portChooser.wantInput ? pal.terminalSourceAccent : pal.terminalSinkAccent);
            } else if (!isDisabled && c.is_unwired) {
                badgeCol = ImGui::ColorConvertFloat4ToU32(theme::getActiveThemePalette().pinUnconnectedOutput);
            }
            dl->AddText(ImVec2(rightX, midY - rightSz.y * 0.5f), badgeCol, rightTag.c_str());

            ImGui::EndDisabled();
            ImGui::PopID();
        }
    }
    ImGui::EndChild();

    // Footer quick-action when >= 2 unwired candidate ports exist (except step 0 of DualSubgraph)
    const bool allowConnectAll =
        unwiredConnectablePortIds.size() >= 2 &&
        !(m_portChooser.mode == PortChooserMode::DualSubgraph && m_portChooser.dualStep == 0);
    if (allowConnectAll) {
        ImGui::Separator();
        char btnLbl[64];
        std::snprintf(btnLbl, sizeof(btnLbl), "Connect All Unwired (%zu)", unwiredConnectablePortIds.size());
        if (ImGui::Button(btnLbl, ImVec2(-FLT_MIN, 0.0f))) {
            commitChosenPorts(unwiredConnectablePortIds);
        }
    }

    ImGui::EndPopup();
}

void FactoryNodeEditor::drawRenameSubgraphPopup() {
    if (m_openRenameSubgraphPopupDeferred) {
        m_openRenameSubgraphPopupDeferred = false;
        ImGui::SetNextWindowPos(ImGui::GetMousePos(), ImGuiCond_Appearing, ImVec2(0.0f, 0.0f));
        ImGui::OpenPopup("##RenameSubgraphPopup");
    }

    if (!ImGui::BeginPopup("##RenameSubgraphPopup")) {
        m_renameSubgraphPopupOpen = false;
        return;
    }
    m_renameSubgraphPopupOpen = true;

    const Subgraph* sg = m_graph ? m_graph->getSubgraph(m_renameSubgraphPopupId) : nullptr;
    if (!sg) {
        m_renameSubgraphPopupOpen = false;
        ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        return;
    }

    ImGui::TextDisabled("Rename Subgraph");
    if (m_renameSubgraphPopupFocusNext) {
        ImGui::SetKeyboardFocusHere();
        m_renameSubgraphPopupFocusNext = false;
    }
    ImGui::SetNextItemWidth(220.0f);
    const bool submitted = ImGui::InputText(
        "##rename_sg_input",
        m_renameSubgraphPopupBuf,
        sizeof(m_renameSubgraphPopupBuf),
        ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);

    auto commitRename = [&]() {
        std::string newName(m_renameSubgraphPopupBuf);
        // Trim leading/trailing whitespace
        const size_t first = newName.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) {
            newName.clear();
        } else {
            const size_t last = newName.find_last_not_of(" \t\r\n");
            newName = newName.substr(first, last - first + 1);
        }
        if (!newName.empty() && newName != sg->name) {
            executeCommand(std::make_unique<RenameSubgraphCommand>(sg->id, sg->name, std::move(newName)));
        }
        m_renameSubgraphPopupOpen = false;
        ImGui::CloseCurrentPopup();
    };

    if (submitted) {
        commitRename();
    } else if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
        m_renameSubgraphPopupOpen = false;
        ImGui::CloseCurrentPopup();
    } else {
        if (ImGui::Button("OK##rename_sg_ok", ImVec2(106.0f, 0.0f))) {
            commitRename();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel##rename_sg_cancel", ImVec2(106.0f, 0.0f))) {
            m_renameSubgraphPopupOpen = false;
            ImGui::CloseCurrentPopup();
        }
    }

    ImGui::EndPopup();
}


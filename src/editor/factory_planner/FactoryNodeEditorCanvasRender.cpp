#define IMGUI_DEFINE_MATH_OPERATORS
#include "FactoryNodeEditor.h"
#include "FactoryNodeEditorInternal.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_node_editor.h"
#include "imgui_node_editor_internal.h"

#include <algorithm>
#include <cfloat>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "common/IdUtils.h"
#include "common/NumberFormat.h"
#include "core/graph/NodeLayout.h"
#include "editor/Theme.h"
#include "editor/widgets/VectorIcons.h"
#include "services/FontRegistry.h"
#include "services/IconCache.h"
#include "services/SettingsManager.h"

namespace ed = ax::NodeEditor;
using namespace factory_editor_internal;

void FactoryNodeEditor::ensureNodeRenderCacheFresh(NodeDensity density) const {
    const uint64_t topoGen = m_graph ? m_graph->getTopologyGen() : 0;
    const uint64_t evalGen = m_graph ? m_graph->getEvalGen() : 0;
    const uint64_t globRev = m_graph ? m_graph->getGlobalsRevision() : 0;
    const GameData* gdPtr = m_graph ? &m_graph->getGameData() : nullptr;

    if (!m_nodeRenderCacheValid ||
        m_nodeRenderCacheTopologyGen != topoGen ||
        m_nodeRenderCacheEvalGen != evalGen ||
        m_nodeRenderCacheSolveGen != m_solveGen ||
        m_nodeRenderCacheGlobalsRevision != globRev ||
        m_nodeRenderCacheDensity != density ||
        m_nodeRenderCacheGameDataPtr != gdPtr) {
        m_nodeRenderCache.clear();
        m_nodeRenderCacheTopologyGen = topoGen;
        m_nodeRenderCacheEvalGen = evalGen;
        m_nodeRenderCacheSolveGen = m_solveGen;
        m_nodeRenderCacheGlobalsRevision = globRev;
        m_nodeRenderCacheDensity = density;
        m_nodeRenderCacheGameDataPtr = gdPtr;
        m_nodeRenderCacheValid = true;
    }
}

const FactoryNodeEditor::CachedNodeRenderData& FactoryNodeEditor::getOrComputeNodeRenderData(
    const Node& node,
    NodeDensity density) const {
    if (auto it = m_nodeRenderCache.find(node.id); it != m_nodeRenderCache.end()) {
        return it->second;
    }

    CachedNodeRenderData entry;
    const auto& gameDataRef = m_graph->getGameData();
    const gamedata::NodeEval* nodeEval = m_graph->getNodeEval(node.id);
    const gamedata::NodeMetricsResult* nodeMetrics = m_solver ? m_solver->getNodeMetrics(node.id) : nullptr;

    if (!node.isVirtualTerminal() && !node.is_unresolved &&
        density != NodeDensity::Minimal && nodeEval != nullptr) {
        const double solvedCraftsPerSec = (nodeEval->craft_time_s > 1e-9)
            ? (node.machine_count / nodeEval->craft_time_s)
            : 0.0;
        entry.nodeView = gamedata::evaluateNodeView(
            gameDataRef, node.machine_key, node.selected_recipe_key,
            *nodeEval, nodeMetrics, node.machine_count, solvedCraftsPerSec,
            m_graph->getResolvedGlobals());
        entry.hasNodeView = true;
    }

    if (!node.isVirtualTerminal() && nodeEval != nullptr &&
        gameDataRef.findMachine(node.machine_key) != nullptr) {
        entry.resolvedIcon = gamedata::resolveNodeIcon(
            gameDataRef, node.machine_key, *nodeEval,
            node.selected_recipe_key, &m_graph->getResolvedGlobals());
        entry.hasResolvedIcon = true;
    }

    entry.hasInputGlyph = nodeSideHasConstraintGlyph(*m_graph, node, true);
    entry.hasOutputGlyph = nodeSideHasConstraintGlyph(*m_graph, node, false);

    entry.layout = computeNodeLayout(
        node, gameDataRef, density, nodeEval,
        entry.hasNodeView ? &entry.nodeView : nullptr,
        entry.hasInputGlyph, entry.hasOutputGlyph);

    if (entry.layout.isTerminal) {
        if (entry.layout.isTerminalSource && !node.output_ports.empty() && !entry.layout.outputPinRects.empty()) {
            const uint64_t pid = node.output_ports.front();
            if (m_graph->getPort(pid) != nullptr) {
                entry.outputPins.push_back(CachedNodePinAnchor{
                    pid,
                    computePinRowGeometry(
                        entry.layout.outputPinRects.front(), /*isInput=*/false,
                        entry.layout.size.x, /*showLabel=*/false, entry.hasOutputGlyph)
                });
            }
        } else if (!entry.layout.isTerminalSource && !node.input_ports.empty() && !entry.layout.inputPinRects.empty()) {
            const uint64_t pid = node.input_ports.front();
            if (m_graph->getPort(pid) != nullptr) {
                entry.inputPins.push_back(CachedNodePinAnchor{
                    pid,
                    computePinRowGeometry(
                        entry.layout.inputPinRects.front(), /*isInput=*/true,
                        entry.layout.size.x, /*showLabel=*/false, entry.hasInputGlyph)
                });
            }
        }
    } else {
        entry.inputPins.reserve(entry.layout.inputPinRects.size());
        size_t inIdx = 0;
        for (uint64_t pid : node.input_ports) {
            const Port* p = m_graph->getPort(pid);
            if (!p || !p->active || p->resource_key.empty() || !gameDataRef.findResource(p->resource_key)) {
                continue;
            }
            if (inIdx >= entry.layout.inputPinRects.size()) break;
            entry.inputPins.push_back(CachedNodePinAnchor{
                pid,
                computePinRowGeometry(
                    entry.layout.inputPinRects[inIdx++], /*isInput=*/true,
                    entry.layout.size.x, entry.layout.showResourceNames, entry.hasInputGlyph)
            });
        }

        entry.outputPins.reserve(entry.layout.outputPinRects.size());
        size_t outIdx = 0;
        for (uint64_t pid : node.output_ports) {
            const Port* p = m_graph->getPort(pid);
            if (!p || !p->active || p->resource_key.empty() || !gameDataRef.findResource(p->resource_key)) {
                continue;
            }
            if (outIdx >= entry.layout.outputPinRects.size()) break;
            entry.outputPins.push_back(CachedNodePinAnchor{
                pid,
                computePinRowGeometry(
                    entry.layout.outputPinRects[outIdx++], /*isInput=*/false,
                    entry.layout.size.x, entry.layout.showResourceNames, entry.hasOutputGlyph)
            });
        }
    }

    ++m_nodeRenderCacheRecomputeCount;
    auto [insIt, inserted] = m_nodeRenderCache.emplace(node.id, std::move(entry));
    return insIt->second;
}

void FactoryNodeEditor::drawNodes() {
    auto* detailContext = reinterpret_cast<ax::NodeEditor::Detail::EditorContext*>(m_context);
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const NodeDensity density = SettingsManager::instance().getSettings().nodeDensity;
    if (density != m_lastRenderedDensity) {
        m_lastRenderedDensity = density;
        m_quadtreeNeedsRebuild = true;
    }

    ensureNodeRenderCacheFresh(density);

    // Compute current visual view scale ONCE for all zoom-adaptive LOD tiers in this frame.
    // ed::GetCurrentZoom() returns InvScale (1.0f / ViewScale).
    const float canvasInvZoom = ed::GetCurrentZoom();
    const float canvasViewScale = (std::isfinite(canvasInvZoom) && canvasInvZoom > 1e-6f)
        ? (1.0f / canvasInvZoom)
        : 1.0f;
    const bool showOutsidePinPills = (canvasViewScale >= CanvasLodThresholds::kOutsidePinLabelMinZoom);
    const bool showBodyParamWidgets = (canvasViewScale >= CanvasLodThresholds::kBodyParamWidgetMinZoom);
    const bool useSimplifiedCardLod = (canvasViewScale < CanvasLodThresholds::kSilhouetteMinZoom);
    const bool showSilhouetteIcons = (canvasViewScale >= CanvasLodThresholds::kSilhouetteIconMinZoom);
    m_lastFrameSilhouetteLod = useSimplifiedCardLod;

    ImVec2 screenMin = m_windowPos;
    ImVec2 screenMax = m_windowPos + m_windowSize;
    ImVec2 s2cMin = ed::ScreenToCanvas(screenMin);
    ImVec2 s2cMax = ed::ScreenToCanvas(screenMax);

    ImVec2 canvasMin = s2cMin;
    ImVec2 canvasMax = s2cMax;
    if (detailContext) {
        ImRect vr = detailContext->GetViewRect();
        canvasMin = vr.Min;
        canvasMax = vr.Max;
    }
    if (canvasMin.x > canvasMax.x) std::swap(canvasMin.x, canvasMax.x);
    if (canvasMin.y > canvasMax.y) std::swap(canvasMin.y, canvasMax.y);

    auto visibleNodes = getVisibleNodes(canvasMin, canvasMax);

    std::unordered_set<uint64_t> visibleNodeIds;
    std::unordered_set<uint64_t> visibleSubgraphIds;
    std::unordered_set<uint64_t> visiblePortalIds;
    visibleNodeIds.reserve(visibleNodes.size());
    for (const auto& nd : visibleNodes) {
        switch (nd.kind) {
            case IdUtils::NodeIdKind::RealNode:
                visibleNodeIds.insert(nd.nodeId);
                break;
            case IdUtils::NodeIdKind::SubgraphCard:
                visibleSubgraphIds.insert(nd.nodeId);
                break;
            case IdUtils::NodeIdKind::BoundaryPortal:
                visiblePortalIds.insert(nd.nodeId);
                break;
            case IdUtils::NodeIdKind::Unknown:
                break;
        }
    }

    auto registerVisualEndpointTarget = [&](const VisualEndpointKey& ep,
                                            std::unordered_set<uint64_t>& nodeSet,
                                            std::unordered_set<uint64_t>& sgSet,
                                            std::unordered_set<uint64_t>& portalSet) {
        switch (ep.kind) {
            case VisualEndpointKind::RealPort: {
                if (const Port* p = m_graph->getPort(ep.id)) {
                    nodeSet.insert(p->node_id);
                }
                break;
            }
            case VisualEndpointKind::SubgraphProxyPin:
                sgSet.insert(ep.id);
                break;
            case VisualEndpointKind::BoundaryPortal:
                portalSet.insert(ep.id);
                break;
        }
    };

    // Keep dragged canvas items (and endpoints of an actively dragged waypoint link) visible mid-drag
    if (detailContext && detailContext->GetDragAction().m_IsActive) {
        for (auto* obj : detailContext->GetDragAction().m_Objects) {
            if (auto* draggedNode = obj ? obj->AsNode() : nullptr) {
                switch (IdUtils::classifyNodeId(draggedNode->m_ID)) {
                    case IdUtils::NodeIdKind::RealNode:
                        visibleNodeIds.insert(IdUtils::fromNodeId(draggedNode->m_ID));
                        break;
                    case IdUtils::NodeIdKind::SubgraphCard:
                        visibleSubgraphIds.insert(IdUtils::fromSubgraphNodeId(draggedNode->m_ID));
                        break;
                    case IdUtils::NodeIdKind::BoundaryPortal:
                        visiblePortalIds.insert(IdUtils::fromPortalNodeId(draggedNode->m_ID));
                        break;
                    case IdUtils::NodeIdKind::Unknown:
                        break;
                }
            }
        }
        if (detailContext->GetDragAction().IsDraggingWaypoint()) {
            const ed::LinkId wpLink = detailContext->GetDragAction().m_DraggedWaypoint.Link;
            if (IdUtils::classifyLinkId(wpLink) == IdUtils::LinkIdKind::RealLink) {
                const uint64_t draggedConnId = IdUtils::fromLinkId(wpLink);
                if (const Connection* draggedConn = m_graph->getConnection(draggedConnId)) {
                    if (const Port* fp = m_graph->getPort(draggedConn->from_port)) {
                        visibleNodeIds.insert(fp->node_id);
                    }
                    if (const Port* tp = m_graph->getPort(draggedConn->to_port)) {
                        visibleNodeIds.insert(tp->node_id);
                    }
                }
            } else if (IdUtils::classifyLinkId(wpLink) == IdUtils::LinkIdKind::VisualLink) {
                if (const CrossingWaypointKey* key = m_subgraphHandles.findVisualLink(IdUtils::fromVisualLinkId(wpLink))) {
                    registerVisualEndpointTarget(key->from, visibleNodeIds, visibleSubgraphIds, visiblePortalIds);
                    registerVisualEndpointTarget(key->to, visibleNodeIds, visibleSubgraphIds, visiblePortalIds);
                }
            }
        }
    }

    // Active wire creation drag pin via public imgui-node-editor API (ADD-6 + Subgraphs spec §5.1)
    const ed::PinId activeCreateEdPin = ed::GetActiveCreatePin();
    IdUtils::PinIdKind dragPinKind = IdUtils::PinIdKind::Unknown;
    uint64_t dragPinId = static_cast<uint64_t>(-1);
    uint64_t dragNodeId = static_cast<uint64_t>(-1);
    uint64_t dragSourceSubgraphId = kRootSubgraphId;
    bool dragIsInput = false;
    std::string dragResourceKey;
    if (activeCreateEdPin != ed::PinId::Invalid) {
        dragPinKind = IdUtils::classifyPinId(activeCreateEdPin);
        switch (dragPinKind) {
            case IdUtils::PinIdKind::RealPin: {
                const uint64_t rawPinId = IdUtils::fromPinId(activeCreateEdPin);
                if (const Port* dp = m_graph->getPort(rawPinId)) {
                    dragPinId = dp->id;
                    dragNodeId = dp->node_id;
                    dragIsInput = m_graph->isInputPort(dp->id);
                    dragResourceKey = dp->resource_key;
                    visibleNodeIds.insert(dp->node_id);
                }
                break;
            }
            case IdUtils::PinIdKind::ProxyPin: {
                if (const ProxyPinHandleKey* pk = m_subgraphHandles.findProxyPin(IdUtils::fromProxyPinId(activeCreateEdPin))) {
                    dragPinId = static_cast<uint64_t>(-2); // Sentinel active drag ID for evaluatePinDragHighlight
                    dragSourceSubgraphId = pk->subgraph_id;
                    dragIsInput = !pk->is_output;
                    dragResourceKey = pk->resource_key;
                    visibleSubgraphIds.insert(pk->subgraph_id);
                }
                break;
            }
            case IdUtils::PinIdKind::PortalPin: {
                const uint64_t peerPortId = IdUtils::fromPortalPinId(activeCreateEdPin);
                visiblePortalIds.insert(peerPortId);
                if (const Port* dp = m_graph->getPort(peerPortId)) {
                    dragPinId = dp->id;
                    dragNodeId = dp->node_id;
                    // On this canvas, an incoming portal (peer is output) presents an output pin,
                    // and an outgoing portal (peer is input) presents an input pin — matching isInputPort(dp->id)!
                    dragIsInput = m_graph->isInputPort(dp->id);
                    dragResourceKey = dp->resource_key;
                }
                break;
            }
            case IdUtils::PinIdKind::Unknown:
                break;
        }
    }
    const bool isDraggingWire = !dragResourceKey.empty();

    if (m_selectedPortId != static_cast<uint64_t>(-1)) {
        if (auto* port = m_graph->getPort(m_selectedPortId)) {
            if (const Node* owner = m_graph->getNode(port->node_id);
                owner && owner->subgraph_id == m_activeSubgraphId) {
                visibleNodeIds.insert(port->node_id);
            }
        }
    }
    if (m_activeParamEdit.active && !m_activeParamEdit.isGlobal) {
        if (const Node* n = m_graph->getNode(m_activeParamEdit.nodeId)) {
            if (n->subgraph_id == m_activeSubgraphId) {
                visibleNodeIds.insert(m_activeParamEdit.nodeId);
            }
        } else {
            m_activeParamEdit = ActiveParamEdit{};
        }
    }

    std::unordered_set<uint64_t> nodesToRegister = visibleNodeIds;
    std::unordered_set<uint64_t> subgraphsToRegister = visibleSubgraphIds;
    std::unordered_set<uint64_t> portalsToRegister = visiblePortalIds;

    // Viewport-cull direct and crossing/bundled links using cached endpoint + waypoint AABBs and
    // register both endpoints of every visible link so their pins exist for ed::Link() and showFlow() (REV-8).
    ensureConnectionBoundsFresh();
    m_visibleConnectionIds.clear();
    m_visibleVisualLinkIndices.clear();
    const Rect viewRect(canvasMin.x, canvasMin.y, canvasMax.x, canvasMax.y);
    const bool validViewRect = viewRect.min.isFinite() && viewRect.max.isFinite();
    const ed::LinkId draggedWpLinkId =
        (detailContext && detailContext->GetDragAction().IsDraggingWaypoint())
            ? detailContext->GetDragAction().m_DraggedWaypoint.Link
            : ed::LinkId::Invalid;
    const ed::LinkId pendingWpLinkId =
        m_pendingSelectWaypoint.has_value()
            ? m_pendingSelectWaypoint->first
            : ed::LinkId::Invalid;

    const uint64_t draggedWpConnId =
        (IdUtils::classifyLinkId(draggedWpLinkId) == IdUtils::LinkIdKind::RealLink)
            ? IdUtils::fromLinkId(draggedWpLinkId)
            : static_cast<uint64_t>(-1);
    const uint64_t pendingWpConnId =
        (IdUtils::classifyLinkId(pendingWpLinkId) == IdUtils::LinkIdKind::RealLink)
            ? IdUtils::fromLinkId(pendingWpLinkId)
            : static_cast<uint64_t>(-1);

    for (const auto& entry : m_cachedConnectionBounds) {
        const bool forceVisible =
            (entry.connectionId == draggedWpConnId) ||
            (entry.connectionId == pendingWpConnId);
        if (forceVisible || (validViewRect && wire_geom::rectsOverlap(entry.bounds, viewRect))) {
            m_visibleConnectionIds.push_back(entry.connectionId);
            nodesToRegister.insert(entry.fromNodeId);
            nodesToRegister.insert(entry.toNodeId);
        }
    }

    const CrossingWaypointKey* draggedWpVisualKey =
        (IdUtils::classifyLinkId(draggedWpLinkId) == IdUtils::LinkIdKind::VisualLink)
            ? m_subgraphHandles.findVisualLink(IdUtils::fromVisualLinkId(draggedWpLinkId))
            : nullptr;
    const CrossingWaypointKey* pendingWpVisualKey =
        (IdUtils::classifyLinkId(pendingWpLinkId) == IdUtils::LinkIdKind::VisualLink)
            ? m_subgraphHandles.findVisualLink(IdUtils::fromVisualLinkId(pendingWpLinkId))
            : nullptr;

    for (const auto& entry : m_cachedVisualLinkBounds) {
        const bool forceVisible =
            (draggedWpVisualKey && entry.key == *draggedWpVisualKey) ||
            (pendingWpVisualKey && entry.key == *pendingWpVisualKey);
        if (forceVisible || (validViewRect && wire_geom::rectsOverlap(entry.bounds, viewRect))) {
            m_visibleVisualLinkIndices.push_back(entry.visualLinkIndex);
            registerVisualEndpointTarget(entry.key.from, nodesToRegister, subgraphsToRegister, portalsToRegister);
            registerVisualEndpointTarget(entry.key.to, nodesToRegister, subgraphsToRegister, portalsToRegister);
        }
    }

    m_debugInfo.visibleNodes = static_cast<int>(
        nodesToRegister.size() + subgraphsToRegister.size() + portalsToRegister.size());

    // Canvas-unit typography constants matching NodeLayoutMetrics::kLayoutEm = 16.0f (D-UI-14)
    constexpr float kCanvasUiFontSize = 13.5f;
    constexpr float kCanvasMathFontSize = 13.5f;
    constexpr float kCanvasMicroFontSize = 11.0f;
    constexpr float kOutsidePillFontSize = 12.0f;

    ImFont* uiFont = FontRegistry::resolveUiFont();
    ImFont* mathFont = FontRegistry::resolveMathFont();
    if (!uiFont) uiFont = ImGui::GetFont();
    if (!mathFont) mathFont = uiFont;

    auto calcTextSize = [](ImFont* font, float size, std::string_view text) -> ImVec2 {
        if (!font || text.empty()) return ImVec2(0.0f, size);
        return font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.data(), text.data() + text.size());
    };
    auto truncateForFont = [&](ImFont* font, float size, const std::string& text, float maxW) -> std::string {
        if (!font || maxW <= 0.0f || text.empty()) return {};
        if (calcTextSize(font, size, text).x <= maxW) return text;
        const char* ellipsis = "...";
        const float ellW = calcTextSize(font, size, ellipsis).x;
        if (ellW >= maxW) return ellipsis;
        const float budget = maxW - ellW;
        size_t lo = 0;
        size_t hi = text.size();
        while (lo < hi) {
            const size_t mid = lo + (hi - lo + 1) / 2;
            if (calcTextSize(font, size, std::string_view(text.data(), mid)).x <= budget) {
                lo = mid;
            } else {
                hi = mid - 1;
            }
        }
        return text.substr(0, lo) + ellipsis;
    };
    auto toU32Alpha = [](const ImVec4& col, float alphaScale = 1.0f) -> ImU32 {
        return ImGui::ColorConvertFloat4ToU32(ImVec4(col.x, col.y, col.z, std::clamp(col.w * alphaScale, 0.0f, 1.0f)));
    };
    auto accentColorFor = [&](PinStatusAccent acc) -> ImVec4 {
        switch (acc) {
            case PinStatusAccent::UnconnectedInput:  return pal.pinUnconnectedInput;
            case PinStatusAccent::UnconnectedOutput: return pal.pinUnconnectedOutput;
            case PinStatusAccent::TerminalSource:    return pal.terminalSourceAccent;
            case PinStatusAccent::TerminalSink:      return pal.terminalSinkAccent;
            case PinStatusAccent::Excess:            return pal.pinExcess;
            case PinStatusAccent::Bottlenecked:      return pal.statusBottleneck;
            case PinStatusAccent::InvalidFormula:    return pal.statusError;
            case PinStatusAccent::None:
            default:                                 return pal.pinWiredNeutral;
        }
    };
    auto glyphColorFor = [&](const PinVisualState& vis) -> ImVec4 {
        switch (vis.constraint_glyph) {
            case ConstraintGlyphKind::Target: return pal.glyphTarget;
            case ConstraintGlyphKind::Limit:  return vis.is_active_cap ? pal.glyphLimitActive : pal.glyphLimit;
            case ConstraintGlyphKind::Push:   return pal.glyphPush;
            case ConstraintGlyphKind::Error:  return pal.statusError;
            case ConstraintGlyphKind::None:
            default:                          return pal.textMuted;
        }
    };

    // Canvas overlay queues rendered after the node loop on c_UserChannel_CanvasOverlay
    struct OutsidePinPill {
        ImVec2 socketPos;
        bool isInput = false;
        std::string text;
        ImVec4 accentColor;
        float alpha = 1.0f;
        bool showSaturationBar = false;
        float saturation = 0.0f;
    };
    std::vector<OutsidePinPill> outsidePills;
    if (showOutsidePinPills) {
        outsidePills.reserve(32);
    }

    std::unordered_map<uint64_t, ImVec2> renderedPinSockets;
    std::unordered_map<uint64_t, ImRect> renderedMachineRects;
    std::vector<FactorySolver::BottleneckCause> hoveredBottleneckCauses;

    const auto& gameDataRef = m_graph->getGameData();
    const bool isDraggingNode = detailContext && detailContext->GetDragAction().m_IsActive;
    ImGuiContext* imguiCtx = ImGui::GetCurrentContext();
    const bool activeItemOutsideCanvas =
        imguiCtx && imguiCtx->ActiveId != 0 &&
        imguiCtx->ActiveIdWindow != nullptr &&
        imguiCtx->ActiveIdWindow != ImGui::GetCurrentWindow();
    const bool canvasHoverAllowed =
        !m_recipePickerOpen &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) &&
        !activeItemOutsideCanvas &&
        ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows | ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);

    std::string deferredTooltip;

    for (const auto& nodeData : nodesToRegister) {
        Node* node = m_graph->getNode(nodeData);
        if (!node) continue;

        const gamedata::NodeEval* nodeEval = m_graph->getNodeEval(node->id);
        const gamedata::NodeMetricsResult* nodeMetrics = m_solver->getNodeMetrics(node->id);
        const Recipe* recipePtr = node->isVirtualTerminal() ? nullptr : gameDataRef.findRecipe(node->selected_recipe_key);

        gamedata::EvalStatus evalStatus = nodeEval ? nodeEval->status : gamedata::EvalStatus::OK;
        if (node->is_unresolved) {
            evalStatus = gamedata::EvalStatus::ERROR;
        }

        const CachedNodeRenderData& cached = getOrComputeNodeRenderData(*node, density);
        const gamedata::EvaluatedNodeView& nodeView = cached.nodeView;
        const bool hasNodeView = cached.hasNodeView;
        const NodeLayout& layout = cached.layout;

        // Keep Node::size synced with deterministic layout (never feed back measured ImGui size)
        if (std::abs(node->size.x - layout.size.x) > 0.5f ||
            std::abs(node->size.y - layout.size.y) > 0.5f) {
            node->size = layout.size;
            m_quadtreeNeedsRebuild = true;
        }

        // Compatible-Pin Dimming node-level check (ADD-6)
        bool nodeHasCompatiblePin = !isDraggingWire || (node->id == dragNodeId);
        if (isDraggingWire && !nodeHasCompatiblePin) {
            auto checkList = [&](const std::vector<uint64_t>& ports, bool isIn) {
                for (uint64_t pid : ports) {
                    const Port* p = m_graph->getPort(pid);
                    if (!p || !p->active || p->resource_key.empty()) continue;
                    const PinDragHighlight hl = evaluatePinDragHighlight(
                        dragPinId, dragNodeId, dragIsInput, dragResourceKey,
                        p->id, node->id, isIn, p->resource_key, p->active);
                    if (hl == PinDragHighlight::Compatible || hl == PinDragHighlight::SourcePin) {
                        return true;
                    }
                }
                return false;
            };
            nodeHasCompatiblePin = checkList(node->input_ports, true) || checkList(node->output_ports, false);
        }
        const bool nodeEffectivelyMuted = m_graph->isNodeEffectivelyMuted(node->id);
        const float nodeDragAlpha = nodeHasCompatiblePin ? 1.0f : 0.55f;
        const float nodeBaseAlpha = (nodeEffectivelyMuted ? 0.55f : 1.0f) * nodeDragAlpha;

        // Node background & border colors
        ImVec4 cardBg = layout.isTerminal
            ? (layout.isTerminalSource ? pal.terminalSourceBg : pal.terminalSinkBg)
            : pal.nodeBg;
        if (nodeEffectivelyMuted) {
            cardBg.w *= 0.48f;
        }
        cardBg.w *= nodeDragAlpha;

        ImVec4 cardBorder = pal.nodeBorder;
        if (evalStatus != gamedata::EvalStatus::OK) {
            cardBorder = evalStatusColor(evalStatus);
        } else if (layout.isTerminal) {
            cardBorder = layout.isTerminalSource ? pal.terminalSourceAccent : pal.terminalSinkAccent;
            cardBorder.w *= (nodeEffectivelyMuted ? 0.50f : 0.72f);
        } else if (nodeEffectivelyMuted) {
            cardBorder = pal.isDark ? ImVec4(0.45f, 0.45f, 0.48f, 0.70f)
                                    : ImVec4(0.55f, 0.55f, 0.58f, 0.70f);
        }
        cardBorder.w *= nodeDragAlpha;

        const ImU32 cardFillOpaqueU32 = ImGui::ColorConvertFloat4ToU32(ImVec4(cardBg.x, cardBg.y, cardBg.z, 1.0f));
        const ed::NodeId nodeId = IdUtils::toNodeId(node->id);

        ed::PushStyleColor(ed::StyleColor_NodeBg, cardBg);
        ed::PushStyleColor(ed::StyleColor_NodeBorder, cardBorder);

        const ImVec2 nodeOrigin(std::floor(node->position.x), std::floor(node->position.y));
        const ImVec2 nodeSize(std::floor(layout.size.x), std::floor(layout.size.y));
        ed::BeginNode(nodeId, nodeOrigin, nodeSize);

        ImDrawList* dl = ImGui::GetWindowDrawList();
        std::string nodeDeferredTip;

        // --------------------------------------------------------------------
        // Far Zoom-Out Silhouette LOD (< 22% visual scale):
        // Lightweight card fill/border/header strip + optional centered icon
        // with exact pin anchor registration and zero per-pin icons/text/widgets.
        // --------------------------------------------------------------------
        if (useSimplifiedCardLod) {
            auto registerSilhouettePin = [&](const CachedNodePinAnchor& anchor, bool isInput) {
                const ImVec2 socketPos(nodeOrigin.x + anchor.geom.socketCenter.x, nodeOrigin.y + anchor.geom.socketCenter.y);
                const ImVec2 hitMin(nodeOrigin.x + anchor.geom.hitRect.min.x, nodeOrigin.y + anchor.geom.hitRect.min.y);
                const ImVec2 hitMax(nodeOrigin.x + anchor.geom.hitRect.max.x, nodeOrigin.y + anchor.geom.hitRect.max.y);
                const ed::PinId edPin = IdUtils::toPinId(anchor.portId);
                ed::BeginPin(edPin, isInput ? ed::PinKind::Input : ed::PinKind::Output);
                ed::PinRect(hitMin, hitMax);
                ed::PinPivotRect(socketPos, socketPos);
                ed::EndPin();
            };

            for (const auto& anchor : cached.inputPins) {
                registerSilhouettePin(anchor, /*isInput=*/true);
            }
            for (const auto& anchor : cached.outputPins) {
                registerSilhouettePin(anchor, /*isInput=*/false);
            }

            if (dl) {
                if (layout.isTerminal) {
                    if (showSilhouetteIcons) {
                        const ImVec4 termAccent = layout.isTerminalSource
                            ? pal.terminalSourceAccent
                            : pal.terminalSinkAccent;
                        const ImVec2 dirCenter(
                            nodeOrigin.x + layout.size.x * 0.5f,
                            nodeOrigin.y + layout.size.y * 0.5f);
                        ui_icons::drawTerminalDirectionGlyph(
                            dl, dirCenter, std::min(layout.size.x, layout.size.y) * 0.50f,
                            layout.isTerminalSource, toU32Alpha(termAccent, nodeBaseAlpha), 1.8f);
                    }
                } else {
                    if (layout.showHeader) {
                        const float borderW = ed::GetStyle().NodeBorderWidth;
                        const float borderInset = 0.5f + 0.5f * borderW;
                        const float innerRounding = std::max(0.0f, ed::GetStyle().NodeRounding - 0.5f * borderW);
                        const ImVec2 hdrMin(nodeOrigin.x + layout.headerRect.min.x + borderInset,
                                            nodeOrigin.y + layout.headerRect.min.y + borderInset);
                        const ImVec2 hdrMax(nodeOrigin.x + layout.headerRect.max.x - borderInset,
                                            nodeOrigin.y + layout.headerRect.max.y);
                        dl->AddRectFilled(hdrMin, hdrMax, toU32Alpha(pal.nodeHeaderBg, nodeBaseAlpha),
                                          innerRounding, ImDrawFlags_RoundCornersTop);
                        if (evalStatus != gamedata::EvalStatus::OK) {
                            dl->AddRectFilled(hdrMin, hdrMax,
                                              toU32Alpha(evalStatusColor(evalStatus), 0.28f * nodeBaseAlpha),
                                              innerRounding, ImDrawFlags_RoundCornersTop);
                        }
                        dl->AddRectFilled(
                            ImVec2(hdrMin.x, hdrMax.y),
                            ImVec2(hdrMax.x, hdrMax.y + 1.0f),
                            toU32Alpha(pal.border, nodeBaseAlpha));
                    } else if (nodeEffectivelyMuted || evalStatus != gamedata::EvalStatus::OK) {
                        const ImVec4 dotCol = nodeEffectivelyMuted ? pal.statusMuted : evalStatusColor(evalStatus);
                        ui_icons::drawStatusDot(dl, ImVec2(nodeOrigin.x + layout.size.x - 7.0f, nodeOrigin.y + 7.0f),
                                                3.2f, toU32Alpha(dotCol, nodeBaseAlpha));
                    }

                    if (showSilhouetteIcons) {
                        if (const Machine* machPtr = gameDataRef.findMachine(node->machine_key)) {
                            const ImVec2 machMin(nodeOrigin.x + layout.machineIconRect.min.x,
                                                 nodeOrigin.y + layout.machineIconRect.min.y);
                            const ImVec2 machMax(nodeOrigin.x + layout.machineIconRect.max.x,
                                                 nodeOrigin.y + layout.machineIconRect.max.y);
                            const ImTextureID machTex = (!cached.hasResolvedIcon || cached.resolvedIcon.icon_id.empty())
                                ? IconCache::instance().getMachineIcon(m_iconPackageId, *machPtr)
                                : IconCache::instance().getMachineIcon(m_iconPackageId, *machPtr, cached.resolvedIcon.icon_id);
                            const ImU32 tint = IM_COL32(255, 255, 255, static_cast<int>(std::round(nodeBaseAlpha * 255.0f)));
                            dl->AddImage(machTex, machMin, machMax, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), tint);
                        }
                    }
                }
            }

            if (layout.isTerminal && ed::GetDoubleClickedNode() == nodeId &&
                !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
                const uint64_t singlePortId = layout.isTerminalSource
                    ? (!cached.outputPins.empty() ? cached.outputPins.front().portId : static_cast<uint64_t>(-1))
                    : (!cached.inputPins.empty() ? cached.inputPins.front().portId : static_cast<uint64_t>(-1));
                if (singlePortId != static_cast<uint64_t>(-1)) {
                    openPinConstraintPopover(
                        singlePortId,
                        ed::CanvasToScreen(ImVec2(nodeOrigin.x, nodeOrigin.y + layout.size.y + 6.0f)));
                }
            }

            ImGui::SetCursorScreenPos(nodeOrigin);
            ImGui::Dummy(ImVec2(layout.size.x, layout.size.y));
            ed::EndNode();
            ed::PopStyleColor(2);

            if (canvasHoverAllowed && deferredTooltip.empty() && node &&
                ed::GetHoveredNode() == nodeId && !m_activeParamEdit.active && !ImGui::IsAnyItemActive()) {
                deferredTooltip = buildNodeTooltipText(*node, nodeEval, nodeMetrics);
            }
            continue;
        }

        auto drawPinRow = [&](const Port& port, const PinRowGeometry& g, bool isInput, bool showLabel) {
            const Resource* resPtr = gameDataRef.findResource(port.resource_key);
            const bool isConnected = !m_graph->getConnectionsForPort(port.id).empty();
            const ConstraintMode resolvedMode = m_solver->getResolvedConstraintMode(port.id);
            const double goalSat = m_solver->getGoalSaturation(port.id);
            const bool isBottlenecked = m_solver->isGoalBottlenecked(port.id);
            const bool isBindingCap = m_solver->isPortBindingCap(port.id);
            const bool hasErr = !port.constraint_expr_error.empty();

            const PinVisualState vis = resolvePinVisualState(
                isInput, isConnected, port.user_constraint, port.constraint_mode,
                resolvedMode, port.excess_rate, goalSat, isBottlenecked, isBindingCap, hasErr);

            const PinDragHighlight dragHL = isDraggingWire
                ? evaluatePinDragHighlight(
                      dragPinId, dragNodeId, dragIsInput, dragResourceKey,
                      port.id, port.node_id, isInput, port.resource_key, port.active)
                : PinDragHighlight::Neutral;

            const float pinAlpha = (nodeEffectivelyMuted ? 0.55f : 1.0f) *
                                   (dragHL == PinDragHighlight::Incompatible ? 0.25f : 1.0f);

            const ImVec2 socketPos(nodeOrigin.x + g.socketCenter.x, nodeOrigin.y + g.socketCenter.y);
            const ImVec2 hitMin(nodeOrigin.x + g.hitRect.min.x, nodeOrigin.y + g.hitRect.min.y);
            const ImVec2 hitMax(nodeOrigin.x + g.hitRect.max.x, nodeOrigin.y + g.hitRect.max.y);

            renderedPinSockets[port.id] = socketPos;

            ImVec4 socketCol = pal.pinWiredNeutral;
            if (vis.accent != PinStatusAccent::None) {
                socketCol = accentColorFor(vis.accent);
            } else if (resPtr && !resPtr->kind.empty()) {
                if (const auto* rkDef = gameDataRef.findResourceKind(resPtr->kind);
                    rkDef && !rkDef->color.empty()) {
                    ImVec4 kindCol;
                    if (ui_icons::parseHexColor(rkDef->color, kindCol)) {
                        socketCol = kindCol;
                    }
                }
            }

            const ed::PinId edPin = IdUtils::toPinId(port.id);
            ed::BeginPin(edPin, isInput ? ed::PinKind::Input : ed::PinKind::Output);
            ed::PinRect(hitMin, hitMax);
            ed::PinPivotRect(socketPos, socketPos);

            if (dl) {
                if (dragHL == PinDragHighlight::Compatible) {
                    dl->AddCircleFilled(socketPos, NodeLayoutMetrics::kPinSocketRadius + 2.5f,
                                        toU32Alpha(pal.pinCompatGlow, 0.24f), 16);
                    dl->AddCircle(socketPos, NodeLayoutMetrics::kPinSocketRadius + 3.5f,
                                  toU32Alpha(pal.pinCompatGlow, 0.95f), 18, 2.0f);
                }

                // 1. Outer edge socket (colorblind-safe distinct geometry)
                ui_icons::drawPinSocket(
                    dl, socketPos, NodeLayoutMetrics::kPinSocketRadius, vis.socket_shape,
                    toU32Alpha(socketCol, pinAlpha), cardFillOpaqueU32, 1.6f);

                // 2. 2px outer status accent strip (opaque-icon-safe)
                if (vis.accent != PinStatusAccent::None) {
                    dl->AddRectFilled(
                        ImVec2(nodeOrigin.x + g.accentRect.min.x, nodeOrigin.y + g.accentRect.min.y),
                        ImVec2(nodeOrigin.x + g.accentRect.max.x, nodeOrigin.y + g.accentRect.max.y),
                        toU32Alpha(accentColorFor(vis.accent), pinAlpha), 1.0f);
                }

                // 3. 1.5px padded framed icon slot (opaque square GTNH textures never hide status)
                const ImVec2 frameMin(nodeOrigin.x + g.iconFrameRect.min.x, nodeOrigin.y + g.iconFrameRect.min.y);
                const ImVec2 frameMax(nodeOrigin.x + g.iconFrameRect.max.x, nodeOrigin.y + g.iconFrameRect.max.y);
                const ImVec2 iconMin(nodeOrigin.x + g.iconInnerRect.min.x, nodeOrigin.y + g.iconInnerRect.min.y);
                const ImVec2 iconMax(nodeOrigin.x + g.iconInnerRect.max.x, nodeOrigin.y + g.iconInnerRect.max.y);

                const ImVec4 frameBgCol = pal.isDark ? ImVec4(0.11f, 0.11f, 0.13f, 0.80f)
                                                     : ImVec4(0.95f, 0.96f, 0.98f, 0.90f);
                const ImVec4 frameBorderCol = (vis.accent != PinStatusAccent::None)
                    ? accentColorFor(vis.accent)
                    : pal.pinIconFrameNeutral;
                dl->AddRectFilled(frameMin, frameMax, toU32Alpha(frameBgCol, pinAlpha), 2.5f);
                if (resPtr != nullptr) {
                    const ImTextureID resTex = IconCache::instance().getResourceIcon(m_iconPackageId, *resPtr);
                    const ImU32 imgTint = IM_COL32(255, 255, 255, static_cast<int>(std::round(pinAlpha * 255.0f)));
                    dl->AddImage(resTex, iconMin, iconMax, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), imgTint);
                } else {
                    const ImVec2 qSz = calcTextSize(uiFont, kCanvasUiFontSize, "?");
                    dl->AddText(uiFont, kCanvasUiFontSize,
                                ImVec2(iconMin.x + (iconMax.x - iconMin.x - qSz.x) * 0.5f,
                                       iconMin.y + (iconMax.y - iconMin.y - qSz.y) * 0.5f),
                                toU32Alpha(pal.statusError, pinAlpha), "?");
                }
                dl->AddRect(frameMin, frameMax, toU32Alpha(frameBorderCol, pinAlpha), 2.5f, 0, 1.0f);

                // 4. Vector constraint glyph (bullseye / cap / double-chevron / error + bottleneck ring)
                if (vis.constraint_glyph != ConstraintGlyphKind::None) {
                    const ImVec2 glyphPos(nodeOrigin.x + g.glyphCenter.x, nodeOrigin.y + g.glyphCenter.y);
                    ui_icons::drawConstraintGlyph(
                        dl, glyphPos, NodeLayoutMetrics::kPinGlyphSize, vis.constraint_glyph,
                        toU32Alpha(glyphColorFor(vis), pinAlpha),
                        vis.is_bottlenecked, toU32Alpha(pal.statusBottleneck, pinAlpha));
                }

                // 5. Detailed mode resource name inside pin row
                if (showLabel && g.labelRect.width() > 6.0f) {
                    const std::string resName = resPtr ? resPtr->name : port.resource_key;
                    const std::string labelText = truncateForFont(uiFont, kCanvasUiFontSize, resName, g.labelRect.width());
                    const ImVec2 textSz = calcTextSize(uiFont, kCanvasUiFontSize, labelText);
                    const float tx = isInput
                        ? (nodeOrigin.x + g.labelRect.min.x)
                        : (nodeOrigin.x + g.labelRect.max.x - textSz.x);
                    const float ty = nodeOrigin.y + g.labelRect.min.y +
                                     (g.labelRect.height() - textSz.y) * 0.5f;
                    dl->AddText(uiFont, kCanvasUiFontSize, ImVec2(tx, ty),
                                toU32Alpha(pal.textPrimary, pinAlpha), labelText.c_str());
                }
            }

            ed::EndPin();

            // Pin hover tooltip & bottleneck cause highlighting
            const bool pinHovered = canvasHoverAllowed && (
                (ed::GetHoveredPin() == edPin) ||
                (!isDraggingNode && ImGui::IsMouseHoveringRect(hitMin, hitMax)));
            if (pinHovered) {
                if (resPtr) {
                    deferredTooltip = buildPinTooltipText(port, *resPtr, vis.has_excess);
                } else {
                    deferredTooltip = "Unresolved resource: " + port.resource_key;
                }
                if (vis.is_bottlenecked) {
                    const auto& causes = m_solver->getPortBottleneckCauses(port.id);
                    hoveredBottleneckCauses.insert(hoveredBottleneckCauses.end(), causes.begin(), causes.end());
                }
            }

            // Queue floating outside pin label on dedicated canvas overlay channel (REV-5)
            // Skip string formatting when zoomed out below outside-label LOD threshold (< 45%).
            if (showOutsidePinPills && vis.show_outside_label) {
                OutsidePinPill pill;
                pill.socketPos = socketPos;
                pill.isInput = isInput;
                pill.alpha = pinAlpha;
                if (vis.is_bottlenecked && port.user_constraint > 0.0) {
                    const double actualDisp = m_graph->toResourceDisplayRate(port.resource_key, port.rate);
                    const std::string actualStr = numfmt::formatNumber(actualDisp, m_graph->getDisplayPrecision());
                    const std::string targetStr = formatResourceValueWithUnit(*m_graph, port.resource_key, port.user_constraint);
                    pill.text = actualStr + " / " + targetStr;
                    pill.accentColor = pal.statusBottleneck;
                    pill.showSaturationBar = (vis.saturation >= 0.0);
                    pill.saturation = static_cast<float>(std::clamp(vis.saturation, 0.0, 1.0));
                } else if (isConnected && vis.has_excess) {
                    pill.text = "+" + formatResourceValueWithUnit(*m_graph, port.resource_key, port.excess_rate);
                    pill.accentColor = pal.pinExcess;
                } else {
                    pill.text = formatResourceValueWithUnit(*m_graph, port.resource_key, port.rate);
                    pill.accentColor = isInput ? pal.pinUnconnectedInput : pal.pinUnconnectedOutput;
                }
                outsidePills.push_back(std::move(pill));
            }
        };

        // --------------------------------------------------------------------
        // Branch A: Compact Virtual ResourceSource / ResourceSink Terminal Card
        // --------------------------------------------------------------------
        if (layout.isTerminal) {
            const ImVec4 termAccent = layout.isTerminalSource ? pal.terminalSourceAccent : pal.terminalSinkAccent;
            if (dl) {
                const ImVec2 dirCenter(
                    nodeOrigin.x + (layout.terminalDirGlyphRect.min.x + layout.terminalDirGlyphRect.max.x) * 0.5f,
                    nodeOrigin.y + (layout.terminalDirGlyphRect.min.y + layout.terminalDirGlyphRect.max.y) * 0.5f);
                ui_icons::drawTerminalDirectionGlyph(
                    dl, dirCenter, layout.terminalDirGlyphRect.height() * 0.92f,
                    layout.isTerminalSource, toU32Alpha(termAccent, nodeBaseAlpha), 1.6f);

                if (layout.showResourceNames && layout.terminalLabelRect.width() > 6.0f) {
                    const std::string resLabel = getResourceDisplayName(gameDataRef, node->virtual_resource_key);
                    const std::string truncLabel = truncateForFont(uiFont, kCanvasUiFontSize, resLabel, layout.terminalLabelRect.width());
                    const ImVec2 tSz = calcTextSize(uiFont, kCanvasUiFontSize, truncLabel);
                    const float tx = layout.isTerminalSource
                        ? (nodeOrigin.x + layout.terminalLabelRect.min.x)
                        : (nodeOrigin.x + layout.terminalLabelRect.max.x - tSz.x);
                    const float ty = nodeOrigin.y + layout.terminalLabelRect.min.y +
                                     (layout.terminalLabelRect.height() - tSz.y) * 0.5f;
                    dl->AddText(uiFont, kCanvasUiFontSize, ImVec2(tx, ty),
                                toU32Alpha(node->is_unresolved ? pal.statusError : pal.textPrimary, nodeBaseAlpha),
                                truncLabel.c_str());
                }
            }

            Port* singlePort = nullptr;
            if (layout.isTerminalSource && !cached.outputPins.empty()) {
                singlePort = m_graph->getPort(cached.outputPins.front().portId);
                if (singlePort) {
                    drawPinRow(*singlePort, cached.outputPins.front().geom, /*isInput=*/false, /*showLabel=*/false);
                }
            } else if (!layout.isTerminalSource && !cached.inputPins.empty()) {
                singlePort = m_graph->getPort(cached.inputPins.front().portId);
                if (singlePort) {
                    drawPinRow(*singlePort, cached.inputPins.front().geom, /*isInput=*/true, /*showLabel=*/false);
                }
            }

            if (singlePort) {
                if (ed::GetDoubleClickedNode() == nodeId && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
                    openPinConstraintPopover(
                        singlePort->id,
                        ed::CanvasToScreen(ImVec2(nodeOrigin.x, nodeOrigin.y + layout.size.y + 6.0f)));
                }
                if (canvasHoverAllowed && ed::GetHoveredNode() == nodeId && m_solver->isGoalBottlenecked(singlePort->id)) {
                    const auto& causes = m_solver->getPortBottleneckCauses(singlePort->id);
                    hoveredBottleneckCauses.insert(hoveredBottleneckCauses.end(), causes.begin(), causes.end());
                }
            }
        } else {
            // ----------------------------------------------------------------
            // Branch B: Deterministic Recipe Node Card (REM-3, REV-5, D-UI-14)
            // ----------------------------------------------------------------

            // 1. Slim Single-Line Header Strip (Default / Detailed)
            if (layout.showHeader && dl) {
                const float borderW = ed::GetStyle().NodeBorderWidth;
                const float borderInset = 0.5f + 0.5f * borderW;
                const float innerRounding = std::max(0.0f, ed::GetStyle().NodeRounding - 0.5f * borderW);
                const ImVec2 hdrMin(nodeOrigin.x + layout.headerRect.min.x, nodeOrigin.y + layout.headerRect.min.y);
                const ImVec2 hdrMax(nodeOrigin.x + layout.headerRect.max.x, nodeOrigin.y + layout.headerRect.max.y);
                dl->AddRectFilled(
                    ImVec2(hdrMin.x + borderInset, hdrMin.y + borderInset),
                    ImVec2(hdrMax.x - borderInset, hdrMax.y),
                    toU32Alpha(pal.nodeHeaderBg, nodeBaseAlpha),
                    innerRounding, ImDrawFlags_RoundCornersTop);
                dl->AddRectFilled(
                    ImVec2(hdrMin.x + borderInset, hdrMax.y),
                    ImVec2(hdrMax.x - borderInset, hdrMax.y + 1.0f),
                    toU32Alpha(pal.border, nodeBaseAlpha));

                constexpr float kHeaderTitleFontSz = 12.5f;
                constexpr float kHeaderBadgeFontSz = 10.0f;
                constexpr float kHeaderPillH = 14.0f;
                constexpr float kHeaderChipIconSz = 11.0f;
                constexpr float kHeaderChipGap = 3.0f;
                constexpr float kHeaderPadX = 5.0f;
                constexpr float kMinTitleSpace = 68.0f;

                float rightCursor = hdrMax.x - kHeaderPadX;
                const float hdrMidY = (hdrMin.y + hdrMax.y) * 0.5f;

                auto drawHeaderPill = [&](const std::string& label, const ImVec4& bgCol, const ImVec4& fgCol,
                                          std::string_view tipText) {
                    if (label.empty()) return;
                    const ImVec2 tSz = calcTextSize(uiFont, kHeaderBadgeFontSz, label);
                    const float pillW = tSz.x + 6.0f;
                    const float pillH = std::min(kHeaderPillH, tSz.y + 2.5f);
                    if (rightCursor - pillW < hdrMin.x + kHeaderPadX + kMinTitleSpace) return;
                    const ImVec2 pMin(rightCursor - pillW, hdrMidY - pillH * 0.5f);
                    const ImVec2 pMax(rightCursor, hdrMidY + pillH * 0.5f);
                    dl->AddRectFilled(pMin, pMax, toU32Alpha(bgCol, nodeBaseAlpha), 3.0f);
                    dl->AddText(uiFont, kHeaderBadgeFontSz,
                                ImVec2(pMin.x + 3.0f, hdrMidY - tSz.y * 0.5f),
                                toU32Alpha(fgCol, nodeBaseAlpha), label.c_str());
                    if (canvasHoverAllowed && !tipText.empty() && ImGui::IsMouseHoveringRect(pMin, pMax)) {
                        nodeDeferredTip = std::string(tipText);
                    }
                    rightCursor = pMin.x - kHeaderChipGap;
                };

                // Status badge (Muted / Unresolved / Blocked / Error / Warning)
                if (nodeEffectivelyMuted) {
                    drawHeaderPill("MUTED", ImVec4(pal.statusMuted.x, pal.statusMuted.y, pal.statusMuted.z, 0.25f),
                                   pal.textMuted, {});
                } else if (evalStatus != gamedata::EvalStatus::OK) {
                    const ImVec4 stCol = evalStatusColor(evalStatus);
                    const char* stLbl = node->is_unresolved ? "ERR"
                        : (evalStatus == gamedata::EvalStatus::BLOCKED ? "BLK"
                           : (evalStatus == gamedata::EvalStatus::ERROR ? "ERR" : "WARN"));
                    drawHeaderPill(stLbl, ImVec4(stCol.x, stCol.y, stCol.z, 0.22f), stCol, {});
                }

                // GameData node_view.header_badges: inline in the slim 20px header with progressive
                // auto-compacting (full [icon + text] -> tinted [icon] chip -> +N overflow pill) so
                // 1-2 badges display in full, 3-4+ badges remain visible/hoverable, and card size never changes.
                if (hasNodeView && !nodeView.header_badges.empty()) {
                    struct HeaderBadgeChip {
                        ImTextureID icon = 0;
                        std::string text;
                        ImFont* font = nullptr;
                        ImVec4 bgCol;
                        ImVec4 borderCol;
                        ImVec4 fgCol;
                        std::string tooltip;
                        std::string compactTooltip;
                        float fullWidth = 0.0f;
                        float compactWidth = 15.0f;
                        float height = kHeaderPillH;
                        bool hasBorder = false;
                        bool iconOnly = false;
                        bool canCompact = false;
                    };

                    std::vector<HeaderBadgeChip> chips;
                    chips.reserve(nodeView.header_badges.size());

                    for (const auto& badge : nodeView.header_badges) {
                        if (!badge.visible) continue;

                        if (badge.kind == gamedata::NodeViewBadgeKind::Setup) {
                            if (recipePtr && !recipePtr->setup.empty()) {
                                for (const auto& sit : recipePtr->setup) {
                                    HeaderBadgeChip chip;
                                    chip.font = mathFont;
                                    chip.text = "x" + formatDoubleScalar("%.4g", sit.amount);
                                    const ImVec2 tSz = calcTextSize(mathFont, kHeaderBadgeFontSz, chip.text);
                                    if (const Resource* sRes = gameDataRef.findResource(sit.resource)) {
                                        chip.icon = IconCache::instance().getResourceIcon(m_iconPackageId, *sRes);
                                    }
                                    chip.bgCol = pal.frameBg;
                                    chip.fgCol = pal.textPrimary;
                                    chip.tooltip = buildSetupChipTooltip(gameDataRef, sit);
                                    chip.compactTooltip = chip.tooltip;
                                    chip.fullWidth = 2.0f + kHeaderChipIconSz + 1.5f + tSz.x + 3.0f;
                                    chip.compactWidth = 15.0f;
                                    chip.canCompact = (chip.icon != 0);
                                    chip.height = kHeaderPillH;
                                    chips.push_back(std::move(chip));
                                }
                            }
                            continue;
                        }

                        HeaderBadgeChip chip;
                        chip.font = uiFont;
                        chip.text = badge.text;
                        chip.bgCol = pal.frameBg;
                        chip.fgCol = pal.textPrimary;

                        if (badge.kind == gamedata::NodeViewBadgeKind::Param) {
                            const gamedata::ParameterDef* pdef = gameDataRef.findParameter(badge.param_id);
                            const std::string paramLabel =
                                (pdef && !pdef->label.empty()) ? pdef->label : badge.param_id;

                            if (!badge.option_set.empty() && !badge.option_key.empty()) {
                                chip.icon = IconCache::instance().getOptionIconIfReady(
                                    m_iconPackageId, badge.option_set, badge.option_key);
                                const gamedata::OptionSet* oset = gameDataRef.findOptionSet(badge.option_set);
                                const gamedata::OptionDef* opt =
                                    (oset != nullptr) ? oset->findOption(badge.option_key) : nullptr;
                                const std::string optLabel = (opt && !opt->label.empty())
                                    ? opt->label
                                    : badge.option_key;
                                chip.tooltip = paramLabel + ": " + optLabel;
                                if (opt && !opt->tooltip.empty()) {
                                    chip.tooltip += "\n" + opt->tooltip;
                                }
                            } else if (!badge.text.empty()) {
                                chip.tooltip = paramLabel + ": " + badge.text;
                            }
                        }

                        if (badge.icon_kind == gamedata::BadgeIconRefKind::Ui && !badge.icon_id.empty()) {
                            chip.icon = IconCache::instance().getUiIconIfReady(m_iconPackageId, badge.icon_id);
                        } else if (badge.icon_kind == gamedata::BadgeIconRefKind::Resource && !badge.icon_id.empty()) {
                            if (const Resource* bRes = gameDataRef.findResource(badge.icon_id)) {
                                chip.icon = IconCache::instance().getResourceIconIfReady(m_iconPackageId, *bRes);
                            }
                        }

                        if (!badge.tooltip.empty()) {
                            chip.tooltip = badge.tooltip;
                        }

                        // Ensure compacted icon chips always expose the exact value in their hover tooltip
                        if (!chip.text.empty()) {
                            if (chip.tooltip.empty()) {
                                chip.tooltip = chip.text;
                                chip.compactTooltip = chip.text;
                            } else if (chip.tooltip.find(chip.text) == std::string::npos) {
                                chip.compactTooltip = chip.tooltip + ": " + chip.text;
                            } else {
                                chip.compactTooltip = chip.tooltip;
                            }
                        } else {
                            chip.compactTooltip = chip.tooltip;
                        }

                        ImVec4 parsedHex;
                        if (!badge.color.empty() && ui_icons::parseHexColor(badge.color, parsedHex)) {
                            chip.bgCol = ImVec4(parsedHex.x, parsedHex.y, parsedHex.z, pal.isDark ? 0.24f : 0.16f);
                            chip.borderCol = ImVec4(parsedHex.x, parsedHex.y, parsedHex.z, 0.72f);
                            chip.hasBorder = true;
                            if (pal.isDark) {
                                chip.fgCol = ImVec4(
                                    std::min(1.0f, parsedHex.x * 0.75f + 0.25f),
                                    std::min(1.0f, parsedHex.y * 0.75f + 0.25f),
                                    std::min(1.0f, parsedHex.z * 0.75f + 0.25f),
                                    1.0f);
                            } else {
                                chip.fgCol = ImVec4(
                                    parsedHex.x * 0.65f,
                                    parsedHex.y * 0.65f,
                                    parsedHex.z * 0.65f,
                                    1.0f);
                            }
                        }

                        if (chip.icon != 0 && !chip.text.empty()) {
                            const ImVec2 tSz = calcTextSize(chip.font, kHeaderBadgeFontSz, chip.text);
                            chip.fullWidth = 2.0f + kHeaderChipIconSz + 1.5f + tSz.x + 3.0f;
                            chip.compactWidth = 15.0f;
                            chip.canCompact = true;
                            chip.height = kHeaderPillH;
                            chips.push_back(std::move(chip));
                        } else if (chip.icon != 0) {
                            chip.iconOnly = true;
                            chip.fullWidth = 15.0f;
                            chip.compactWidth = 15.0f;
                            chip.height = kHeaderPillH;
                            chips.push_back(std::move(chip));
                        } else if (!chip.text.empty()) {
                            const ImVec2 tSz = calcTextSize(chip.font, kHeaderBadgeFontSz, chip.text);
                            chip.fullWidth = tSz.x + 6.0f;
                            chip.compactWidth = chip.fullWidth;
                            chip.height = std::min(kHeaderPillH, tSz.y + 2.5f);
                            chips.push_back(std::move(chip));
                        }
                    }

                    if (!chips.empty()) {
                        const float badgeBudget = std::max(0.0f, rightCursor - (hdrMin.x + kHeaderPadX + kMinTitleSpace));
                        std::vector<bool> useCompact(chips.size(), false);
                        size_t fitCount = chips.size();

                        auto calcUsedWidth = [&](size_t count, size_t overflowCount, float& outOverflowW) -> float {
                            float w = 0.0f;
                            for (size_t i = 0; i < count; ++i) {
                                if (i > 0) w += kHeaderChipGap;
                                w += useCompact[i] ? chips[i].compactWidth : chips[i].fullWidth;
                            }
                            outOverflowW = 0.0f;
                            if (overflowCount > 0) {
                                const std::string ovLbl = "+" + std::to_string(overflowCount);
                                const ImVec2 ovSz = calcTextSize(uiFont, kHeaderBadgeFontSz, ovLbl);
                                outOverflowW = ovSz.x + 6.0f;
                                if (count > 0) w += kHeaderChipGap;
                                w += outOverflowW;
                            }
                            return w;
                        };

                        float overflowPillW = 0.0f;
                        float totalW = calcUsedWidth(fitCount, 0, overflowPillW);

                        // Step 1: Compact lowest-priority icon-bearing chips first so all badges remain visible
                        while (totalW > badgeBudget) {
                            bool compactedOne = false;
                            for (size_t i = fitCount; i-- > 0;) {
                                if (chips[i].canCompact && !useCompact[i]) {
                                    useCompact[i] = true;
                                    compactedOne = true;
                                    break;
                                }
                            }
                            if (!compactedOne) {
                                break;
                            }
                            totalW = calcUsedWidth(fitCount, chips.size() - fitCount, overflowPillW);
                        }

                        // Step 2: If still over budget, drop lowest-priority chips into a "+N" hover pill
                        while (totalW > badgeBudget && fitCount > 0) {
                            --fitCount;
                            totalW = calcUsedWidth(fitCount, chips.size() - fitCount, overflowPillW);
                        }

                        const size_t overflowCount = chips.size() - fitCount;
                        const bool drawOverflow = (overflowCount > 0 && totalW <= badgeBudget);
                        if (fitCount > 0 || drawOverflow) {
                            float x = rightCursor - totalW;
                            const ImU32 iconTint = IM_COL32(255, 255, 255, static_cast<int>(nodeBaseAlpha * 255.0f));
                            for (size_t ci = 0; ci < fitCount; ++ci) {
                                const auto& chip = chips[ci];
                                const bool compact = useCompact[ci];
                                const float cw = compact ? chip.compactWidth : chip.fullWidth;
                                const ImVec2 pMin(x, hdrMidY - chip.height * 0.5f);
                                const ImVec2 pMax(x + cw, hdrMidY + chip.height * 0.5f);

                                if (chip.iconOnly || compact) {
                                    dl->AddRectFilled(pMin, pMax, toU32Alpha(chip.bgCol, nodeBaseAlpha), 3.0f);
                                    if (chip.hasBorder) {
                                        dl->AddRect(pMin, pMax, toU32Alpha(chip.borderCol, nodeBaseAlpha), 3.0f, 0, 1.0f);
                                    }
                                    const float ix = pMin.x + (cw - kHeaderChipIconSz) * 0.5f;
                                    const float iy = hdrMidY - kHeaderChipIconSz * 0.5f;
                                    dl->AddImage(chip.icon, ImVec2(ix, iy),
                                                 ImVec2(ix + kHeaderChipIconSz, iy + kHeaderChipIconSz),
                                                 ImVec2(0, 0), ImVec2(1, 1), iconTint);
                                } else {
                                    dl->AddRectFilled(pMin, pMax, toU32Alpha(chip.bgCol, nodeBaseAlpha), 3.0f);
                                    if (chip.hasBorder) {
                                        dl->AddRect(pMin, pMax, toU32Alpha(chip.borderCol, nodeBaseAlpha), 3.0f, 0, 1.0f);
                                    }
                                    float tx = pMin.x + (chip.icon != 0 ? 2.0f : 3.0f);
                                    if (chip.icon != 0) {
                                        dl->AddImage(
                                            chip.icon,
                                            ImVec2(tx, hdrMidY - kHeaderChipIconSz * 0.5f),
                                            ImVec2(tx + kHeaderChipIconSz, hdrMidY + kHeaderChipIconSz * 0.5f),
                                            ImVec2(0, 0), ImVec2(1, 1), iconTint);
                                        tx += kHeaderChipIconSz + 1.5f;
                                    }
                                    if (!chip.text.empty()) {
                                        const ImVec2 tSz = calcTextSize(chip.font, kHeaderBadgeFontSz, chip.text);
                                        dl->AddText(chip.font, kHeaderBadgeFontSz,
                                                    ImVec2(tx, hdrMidY - tSz.y * 0.5f),
                                                    toU32Alpha(chip.fgCol, nodeBaseAlpha), chip.text.c_str());
                                    }
                                }

                                const std::string& tip = compact ? chip.compactTooltip : chip.tooltip;
                                if (canvasHoverAllowed && !tip.empty() && ImGui::IsMouseHoveringRect(pMin, pMax)) {
                                    nodeDeferredTip = tip;
                                }
                                x += cw + kHeaderChipGap;
                            }

                            if (drawOverflow) {
                                const std::string ovLbl = "+" + std::to_string(overflowCount);
                                const ImVec2 ovSz = calcTextSize(uiFont, kHeaderBadgeFontSz, ovLbl);
                                const ImVec2 pMin(x, hdrMidY - kHeaderPillH * 0.5f);
                                const ImVec2 pMax(x + overflowPillW, hdrMidY + kHeaderPillH * 0.5f);
                                dl->AddRectFilled(pMin, pMax, toU32Alpha(pal.frameBg, nodeBaseAlpha), 3.0f);
                                dl->AddRect(pMin, pMax, toU32Alpha(pal.border, nodeBaseAlpha), 3.0f, 0, 1.0f);
                                dl->AddText(uiFont, kHeaderBadgeFontSz,
                                            ImVec2(pMin.x + 3.0f, hdrMidY - ovSz.y * 0.5f),
                                            toU32Alpha(pal.textMuted, nodeBaseAlpha), ovLbl.c_str());
                                if (canvasHoverAllowed && ImGui::IsMouseHoveringRect(pMin, pMax)) {
                                    std::string ovTip;
                                    for (size_t oi = fitCount; oi < chips.size(); ++oi) {
                                        const std::string& line = !chips[oi].compactTooltip.empty()
                                            ? chips[oi].compactTooltip
                                            : chips[oi].text;
                                        if (line.empty()) continue;
                                        if (!ovTip.empty()) ovTip += "\n";
                                        ovTip += line;
                                    }
                                    if (!ovTip.empty()) {
                                        nodeDeferredTip = std::move(ovTip);
                                    }
                                }
                            }

                            rightCursor = rightCursor - totalW - kHeaderChipGap;
                        }
                    }
                }

                // Recipe / node title on left
                const float titleAvailW = std::max(0.0f, rightCursor - (hdrMin.x + kHeaderPadX));
                if (titleAvailW > 8.0f) {
                    const std::string titleStr = truncateForFont(uiFont, kHeaderTitleFontSz, node->name, titleAvailW);
                    const ImVec2 tSz = calcTextSize(uiFont, kHeaderTitleFontSz, titleStr);
                    dl->AddText(uiFont, kHeaderTitleFontSz,
                                ImVec2(hdrMin.x + kHeaderPadX, hdrMidY - tSz.y * 0.5f),
                                toU32Alpha(pal.textPrimary, nodeBaseAlpha), titleStr.c_str());
                }
            } else if (!layout.showHeader && dl && (nodeEffectivelyMuted || evalStatus != gamedata::EvalStatus::OK)) {
                // Minimal density status dot in top-right corner
                const ImVec4 dotCol = nodeEffectivelyMuted ? pal.statusMuted : evalStatusColor(evalStatus);
                ui_icons::drawStatusDot(dl, ImVec2(nodeOrigin.x + layout.size.x - 7.0f, nodeOrigin.y + 7.0f),
                                        3.2f, toU32Alpha(dotCol, nodeBaseAlpha));
            }

            // 2. Left (Input) Pin Column
            for (const auto& anchor : cached.inputPins) {
                if (const Port* p = m_graph->getPort(anchor.portId)) {
                    drawPinRow(*p, anchor.geom, /*isInput=*/true, layout.showResourceNames);
                }
            }

            // 3. Right (Output) Pin Column
            for (const auto& anchor : cached.outputPins) {
                if (const Port* p = m_graph->getPort(anchor.portId)) {
                    drawPinRow(*p, anchor.geom, /*isInput=*/false, layout.showResourceNames);
                }
            }

            // 4. Middle Column: Dynamic Machine Icon + Corner icon_badge
            const Machine* machPtr = gameDataRef.findMachine(node->machine_key);
            const ImVec2 machMin(nodeOrigin.x + layout.machineIconRect.min.x, nodeOrigin.y + layout.machineIconRect.min.y);
            const ImVec2 machMax(nodeOrigin.x + layout.machineIconRect.max.x, nodeOrigin.y + layout.machineIconRect.max.y);
            if (dl) {
                if (machPtr) {
                    const gamedata::ResolvedNodeIcon& resolvedIcon = cached.resolvedIcon;
                    const ImTextureID machTex = (!cached.hasResolvedIcon || resolvedIcon.icon_id.empty())
                        ? IconCache::instance().getMachineIcon(m_iconPackageId, *machPtr)
                        : IconCache::instance().getMachineIcon(m_iconPackageId, *machPtr, resolvedIcon.icon_id);
                    const ImU32 tint = IM_COL32(255, 255, 255, static_cast<int>(std::round(nodeBaseAlpha * 255.0f)));
                    dl->AddImage(machTex, machMin, machMax, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), tint);

                    // Corner icon_badge(s) (ADD-3 §1)
                    auto anchorCorner = [&](gamedata::IconBadgePosition pos, float bw, float bh) -> ImVec2 {
                        switch (pos) {
                            case gamedata::IconBadgePosition::TopLeft:
                                return ImVec2(machMin.x - 2.0f, machMin.y - 2.0f);
                            case gamedata::IconBadgePosition::TopRight:
                                return ImVec2(machMax.x - bw + 2.0f, machMin.y - 2.0f);
                            case gamedata::IconBadgePosition::BottomLeft:
                                return ImVec2(machMin.x - 2.0f, machMax.y - bh + 2.0f);
                            case gamedata::IconBadgePosition::BottomRight:
                            default:
                                return ImVec2(machMax.x - bw + 2.0f, machMax.y - bh + 2.0f);
                        }
                    };
                    for (const auto& b : resolvedIcon.badges) {
                        const ImTextureID badgeTex = (!b.option_set.empty() && !b.option_key.empty())
                            ? IconCache::instance().getOptionIconIfReady(
                                  m_iconPackageId, b.option_set, b.option_key)
                            : 0;
                        bool drewBadge = false;
                        ImVec2 bMin{};
                        ImVec2 bMax{};
                        if (badgeTex != 0) {
                            const float bSz = 15.0f;
                            bMin = anchorCorner(b.position, bSz, bSz);
                            bMax = ImVec2(bMin.x + bSz, bMin.y + bSz);
                            dl->AddImage(badgeTex, bMin, bMax, ImVec2(0, 0), ImVec2(1, 1), tint);
                            drewBadge = true;
                        } else if (!b.icon_only && !b.label.empty()) {
                            const ImVec2 tSz = calcTextSize(uiFont, kCanvasMicroFontSize, b.label);
                            const float bw = std::min(38.0f, tSz.x + 6.0f);
                            const float bh = 14.0f;
                            bMin = anchorCorner(b.position, bw, bh);
                            bMax = ImVec2(bMin.x + bw, bMin.y + bh);
                            ImVec4 bgCol = pal.accent;
                            if (!b.color.empty()) {
                                ui_icons::parseHexColor(b.color, bgCol);
                            }
                            const ImVec4 fgCol = ui_icons::contrastingTextColor(bgCol);
                            dl->AddRectFilled(bMin, bMax, toU32Alpha(bgCol, nodeBaseAlpha), 2.5f);
                            dl->AddRect(bMin, bMax, cardFillOpaqueU32, 2.5f, 0, 1.0f);
                            const std::string bLbl = truncateForFont(uiFont, kCanvasMicroFontSize, b.label, bw - 4.0f);
                            const ImVec2 btSz = calcTextSize(uiFont, kCanvasMicroFontSize, bLbl);
                            dl->AddText(uiFont, kCanvasMicroFontSize,
                                        ImVec2(bMin.x + (bw - btSz.x) * 0.5f, bMin.y + (bh - btSz.y) * 0.5f),
                                        toU32Alpha(fgCol, nodeBaseAlpha), bLbl.c_str());
                            drewBadge = true;
                        }
                        if (drewBadge && canvasHoverAllowed && deferredTooltip.empty() && nodeDeferredTip.empty() &&
                            !isDraggingNode && ImGui::IsMouseHoveringRect(bMin, bMax)) {
                            const gamedata::ParameterDef* bpdef = gameDataRef.findParameter(b.param_id);
                            const std::string pLbl = (bpdef && !bpdef->label.empty()) ? bpdef->label : b.param_id;
                            const gamedata::OptionSet* boset = gameDataRef.findOptionSet(b.option_set);
                            const gamedata::OptionDef* bopt =
                                (boset != nullptr) ? boset->findOption(b.option_key) : nullptr;
                            const std::string oLbl = (bopt && !bopt->label.empty()) ? bopt->label : b.label;
                            nodeDeferredTip = pLbl.empty() ? oLbl : (pLbl + ": " + oLbl);
                            if (!b.tooltip.empty()) {
                                nodeDeferredTip += "\n" + b.tooltip;
                            }
                        }
                    }
                } else {
                    dl->AddRectFilled(machMin, machMax, toU32Alpha(pal.frameBg, nodeBaseAlpha), 4.0f);
                    const ImVec2 qSz = calcTextSize(uiFont, kCanvasUiFontSize, "?");
                    dl->AddText(uiFont, kCanvasUiFontSize,
                                ImVec2((machMin.x + machMax.x - qSz.x) * 0.5f,
                                       (machMin.y + machMax.y - qSz.y) * 0.5f),
                                toU32Alpha(pal.statusError, nodeBaseAlpha), "?");
                }
            }
            if (canvasHoverAllowed && deferredTooltip.empty() && nodeDeferredTip.empty() &&
                !isDraggingNode && ImGui::IsMouseHoveringRect(machMin, machMax)) {
                nodeDeferredTip = buildNodeTooltipText(*node, nodeEval, nodeMetrics);
            }

            // 5. Machine Count & Interactive Constraint Target (same popover UX as pin constraints:
            // hover lights up background + underline; right-click or double-click opens Machine Constraint Popover)
            const ImVec2 mcMin(nodeOrigin.x + layout.machineCountRect.min.x, nodeOrigin.y + layout.machineCountRect.min.y);
            const ImVec2 mcMax(nodeOrigin.x + layout.machineCountRect.max.x, nodeOrigin.y + layout.machineCountRect.max.y);

            const bool mcHasError = !node->machine_constraint_error.empty();
            const bool mcHasConstraint = (node->machine_constraint >= 0.0);
            const ConstraintMode mcResolvedMode = m_solver->getResolvedNodeConstraintMode(node->id);
            const bool mcBottlenecked = m_solver->isNodeGoalBottlenecked(node->id);
            const bool mcBindingCap = m_solver->isNodeMachineBindingCap(node->id);

            ConstraintGlyphKind mcGlyph = ConstraintGlyphKind::None;
            if (mcHasError) {
                mcGlyph = ConstraintGlyphKind::Error;
            } else if (mcHasConstraint) {
                if (mcResolvedMode == ConstraintMode::LIMIT) mcGlyph = ConstraintGlyphKind::Limit;
                else if (mcResolvedMode == ConstraintMode::PUSH) mcGlyph = ConstraintGlyphKind::Push;
                else mcGlyph = ConstraintGlyphKind::Target;
            }

            const std::string pureCountStr = numfmt::formatNumber(
                node->machine_count, m_graph->getDisplayPrecision());
            const ImVec2 countSz = calcTextSize(mathFont, kCanvasMathFontSize, pureCountStr);
            const float glyphW = (mcGlyph != ConstraintGlyphKind::None) ? (NodeLayoutMetrics::kPinGlyphSize + 3.0f) : 0.0f;
            const float totalW = countSz.x + glyphW;
            const float centerX = (mcMin.x + mcMax.x) * 0.5f;
            const float startX = mcMin.x + std::max(0.0f, (mcMax.x - mcMin.x - totalW) * 0.5f);
            const float midY = (mcMin.y + mcMax.y) * 0.5f;

            constexpr float kMachineHoverPadX = 6.0f;
            constexpr float kMachineHoverMinW = 28.0f;
            const float mcPillW = std::min(mcMax.x - mcMin.x, std::max(kMachineHoverMinW, totalW + kMachineHoverPadX * 2.0f));
            const ImVec2 mcHitMin(centerX - mcPillW * 0.5f, mcMin.y);
            const ImVec2 mcHitMax(centerX + mcPillW * 0.5f, mcMax.y);
            renderedMachineRects[node->id] = ImRect(mcHitMin, mcHitMax);

            const ed::NodeId hoveredEdNode = ed::GetHoveredNode();
            const bool mcHovered = canvasHoverAllowed && !isDraggingNode && !isDraggingWire &&
                                   ed::GetHoveredPin() == ed::PinId::Invalid &&
                                   (hoveredEdNode == nodeId || hoveredEdNode == ed::NodeId::Invalid) &&
                                   ImGui::IsMouseHoveringRect(mcHitMin, mcHitMax);

            ImVec4 countCol = pal.textPrimary;
            if (mcHasError) countCol = pal.statusError;
            else if (mcBottlenecked) countCol = pal.statusBottleneck;

            if (dl) {
                if (mcHovered) {
                    const ImVec4 hoverBgCol = pal.isDark
                        ? ImVec4(pal.hover.x, pal.hover.y, pal.hover.z, 0.24f)
                        : ImVec4(pal.hover.x, pal.hover.y, pal.hover.z, 0.16f);
                    const ImVec4 hoverBorderCol = pal.isDark
                        ? ImVec4(pal.hover.x, pal.hover.y, pal.hover.z, 0.60f)
                        : ImVec4(pal.hover.x, pal.hover.y, pal.hover.z, 0.50f);
                    dl->AddRectFilled(mcHitMin, mcHitMax, toU32Alpha(hoverBgCol, nodeBaseAlpha), 3.5f);
                    dl->AddRect(mcHitMin, mcHitMax, toU32Alpha(hoverBorderCol, nodeBaseAlpha), 3.5f, 0, 1.0f);
                }

                dl->AddText(mathFont, kCanvasMathFontSize,
                            ImVec2(startX, midY - countSz.y * 0.5f),
                            toU32Alpha(countCol, nodeBaseAlpha), pureCountStr.c_str());

                if (mcGlyph != ConstraintGlyphKind::None) {
                    ImVec4 gCol = pal.glyphTarget;
                    if (mcGlyph == ConstraintGlyphKind::Error) gCol = pal.statusError;
                    else if (mcGlyph == ConstraintGlyphKind::Limit) gCol = mcBindingCap ? pal.glyphLimitActive : pal.glyphLimit;
                    else if (mcGlyph == ConstraintGlyphKind::Push) gCol = pal.glyphPush;

                    const ImVec2 gCenter(startX + countSz.x + 3.0f + NodeLayoutMetrics::kPinGlyphSize * 0.5f, midY);
                    ui_icons::drawConstraintGlyph(
                        dl, gCenter, NodeLayoutMetrics::kPinGlyphSize, mcGlyph,
                        toU32Alpha(gCol, nodeBaseAlpha),
                        mcBottlenecked, toU32Alpha(pal.statusBottleneck, nodeBaseAlpha));
                }

                if (mcHovered) {
                    const ImVec4 underlineCol = mcHasError
                        ? pal.statusError
                        : (mcBottlenecked ? pal.statusBottleneck : pal.hover);
                    const float underlineY = std::min(mcHitMax.y - 2.5f, midY + countSz.y * 0.5f - 0.5f);
                    dl->AddLine(ImVec2(startX, underlineY),
                                ImVec2(startX + totalW, underlineY),
                                toU32Alpha(underlineCol, 0.90f * nodeBaseAlpha), 1.25f);
                }
            }

            if (mcHovered) {
                ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
                if (mcBottlenecked) {
                    const auto& causes = m_solver->getNodeBottleneckCauses(node->id);
                    hoveredBottleneckCauses.insert(hoveredBottleneckCauses.end(), causes.begin(), causes.end());
                }
                if (!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
                    if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                        m_rightClickMachineCountNodeId = node->id;
                    }
                    const bool cleanRightRelease =
                        ImGui::IsMouseReleased(ImGuiMouseButton_Right) &&
                        !ImGui::IsMouseDragPastThreshold(ImGuiMouseButton_Right);
                    if (cleanRightRelease && m_rightClickMachineCountNodeId == node->id) {
                        m_pendingMachineContextMenuNodeId = node->id;
                        m_rightClickMachineCountNodeId = static_cast<uint64_t>(-1);
                    } else if (ed::GetDoubleClickedNode() == nodeId) {
                        openMachineConstraintPopover(node->id, ed::CanvasToScreen(ImGui::GetMousePos()));
                    }
                }
                if (deferredTooltip.empty() && nodeDeferredTip.empty() && node) {
                    nodeDeferredTip = buildNodeTooltipText(*node, nodeEval, nodeMetrics) +
                                      "\nRight-click or double-click to edit machine constraint";
                }
            }

            // 6. Detailed Mode Machine Name Subtitle
            if (layout.showMachineSubtitle && dl && machPtr) {
                const ImVec2 subMin(nodeOrigin.x + layout.machineSubtitleRect.min.x,
                                    nodeOrigin.y + layout.machineSubtitleRect.min.y);
                const float subW = layout.machineSubtitleRect.width();
                const std::string subText = truncateForFont(uiFont, kCanvasMicroFontSize, machPtr->name, subW);
                const ImVec2 subSz = calcTextSize(uiFont, kCanvasMicroFontSize, subText);
                dl->AddText(uiFont, kCanvasMicroFontSize,
                            ImVec2(subMin.x + std::max(0.0f, (subW - subSz.x) * 0.5f),
                                   subMin.y + (layout.machineSubtitleRect.height() - subSz.y) * 0.5f),
                            toU32Alpha(pal.textMuted, nodeBaseAlpha), subText.c_str());
            }

            // 7. Declarative node_view.rows in full-width bottom footer band (Default / Detailed)
            if (layout.showBodyExtras && hasNodeView && !layout.bodyRowRects.empty()) {
                if (dl && layout.footerRect.height() > 0.0f) {
                    const float borderW = ed::GetStyle().NodeBorderWidth;
                    const float borderInset = 0.5f + 0.5f * borderW;
                    const float innerRounding = std::max(0.0f, ed::GetStyle().NodeRounding - 0.5f * borderW);
                    const ImVec2 fMin(nodeOrigin.x + layout.footerRect.min.x, nodeOrigin.y + layout.footerRect.min.y);
                    const ImVec2 fMax(nodeOrigin.x + layout.footerRect.max.x, nodeOrigin.y + layout.footerRect.max.y);
                    dl->AddRectFilled(
                        ImVec2(fMin.x + borderInset, fMin.y + 1.0f),
                        ImVec2(fMax.x - borderInset, fMax.y - borderInset),
                        toU32Alpha(pal.nodeHeaderBg, 0.45f * nodeBaseAlpha),
                        innerRounding, ImDrawFlags_RoundCornersBottom);
                    dl->AddRectFilled(
                        ImVec2(fMin.x + borderInset, fMin.y),
                        ImVec2(fMax.x - borderInset, fMin.y + 1.0f),
                        toU32Alpha(pal.border, nodeBaseAlpha));
                }
                const bool allowInteractiveParamWidgets =
                    showBodyParamWidgets ||
                    (m_activeParamEdit.active && !m_activeParamEdit.isGlobal && m_activeParamEdit.nodeId == node->id);
                bool pushedBodyWidgetScope = false;

                size_t rowRectIdx = 0;
                for (const auto& row : nodeView.rows) {
                    if (!row.visible) continue;
                    if (rowRectIdx >= layout.bodyRowRects.size()) break;
                    const Rect& rRect = layout.bodyRowRects[rowRectIdx++];
                    const ImVec2 rMin(nodeOrigin.x + rRect.min.x, nodeOrigin.y + rRect.min.y);
                    const ImVec2 rMax(nodeOrigin.x + rRect.max.x, nodeOrigin.y + rRect.max.y);
                    const float rW = rRect.width();
                    const float rMidY = (rMin.y + rMax.y) * 0.5f;

                    switch (row.kind) {
                        case gamedata::NodeViewRowKind::Param: {
                            if (!allowInteractiveParamWidgets) {
                                break;
                            }
                            if (const auto* pdef = gameDataRef.findParameter(row.id)) {
                                const auto pui = resolveEffectiveParamUi(gameDataRef, nodeEval, *pdef);
                                if (pui.visible) {
                                    if (!pushedBodyWidgetScope) {
                                        char nidBuf[32];
                                        snprintf(nidBuf, sizeof(nidBuf), "##nbody_%" PRIu64, node->id);
                                        ImGui::PushID(nidBuf);
                                        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(3.0f, 1.0f));
                                        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(3.0f, 0.0f));
                                        if (nodeBaseAlpha < 0.999f) {
                                            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * nodeBaseAlpha);
                                        }
                                        pushedBodyWidgetScope = true;
                                    }
                                    ImGui::SetCursorScreenPos(rMin);
                                    ScopedFont uiScope(uiFont, 12.5f);
                                    std::string* tipTarget = (canvasHoverAllowed && deferredTooltip.empty() && nodeDeferredTip.empty())
                                        ? &nodeDeferredTip
                                        : nullptr;
                                    drawSingleParameterWidget(*node, *pdef, pui, /*inNodeBody=*/true, rW, tipTarget);
                                    // Refresh pointers in case live param edit re-evaluated/re-solved
                                    node = m_graph->getNode(nodeData);
                                    nodeEval = m_graph->getNodeEval(nodeData);
                                    nodeMetrics = m_solver->getNodeMetrics(nodeData);
                                    if (!node) break;
                                }
                            }
                            break;
                        }
                        case gamedata::NodeViewRowKind::Metric: {
                            if (!dl || !nodeMetrics || evalStatus == gamedata::EvalStatus::BLOCKED ||
                                evalStatus == gamedata::EvalStatus::ERROR) {
                                break;
                            }
                            const auto* mdef = gameDataRef.findMetric(row.id);
                            const auto* nm = nodeMetrics->findMetric(row.id);
                            if (!mdef || !nm || !nm->enabled) break;
                            const std::string mLabel = !row.label.empty()
                                ? row.label
                                : (!mdef->label.empty() ? mdef->label : mdef->id);
                            const bool isMetricErr = (nm->status == gamedata::EvalStatus::ERROR);
                            const std::string valStr = isMetricErr
                                ? std::string("Error")
                                : formatMetricValueString(*mdef, nm->value, *m_graph);
                            const ImVec2 valSz = calcTextSize(mathFont, kCanvasMicroFontSize + 1.0f, valStr);
                            const float lblBudget = std::max(0.0f, rW - valSz.x - 4.0f);
                            const std::string truncLbl = truncateForFont(uiFont, kCanvasMicroFontSize + 1.0f, mLabel, lblBudget);
                            const ImVec2 lblSz = calcTextSize(uiFont, kCanvasMicroFontSize + 1.0f, truncLbl);
                            dl->AddText(uiFont, kCanvasMicroFontSize + 1.0f,
                                        ImVec2(rMin.x, rMidY - lblSz.y * 0.5f),
                                        toU32Alpha(pal.textMuted, nodeBaseAlpha), truncLbl.c_str());
                            dl->AddText(mathFont, kCanvasMicroFontSize + 1.0f,
                                        ImVec2(rMax.x - valSz.x, rMidY - valSz.y * 0.5f),
                                        toU32Alpha(isMetricErr ? pal.statusError : pal.textPrimary, nodeBaseAlpha),
                                        valStr.c_str());
                            if (canvasHoverAllowed && deferredTooltip.empty() && nodeDeferredTip.empty() &&
                                !isDraggingNode && ImGui::IsMouseHoveringRect(rMin, rMax)) {
                                nodeDeferredTip = (isMetricErr && !nm->error_message.empty())
                                    ? nm->error_message
                                    : buildNodeTooltipText(*node, nodeEval, nodeMetrics);
                            }
                            break;
                        }
                        case gamedata::NodeViewRowKind::Setup: {
                            if (!dl || !recipePtr || recipePtr->setup.empty()) break;
                            float curX = rMin.x;
                            const float iconSz = 14.0f;
                            for (const auto& item : recipePtr->setup) {
                                const std::string amtText = "x" + formatDoubleScalar("%.4g", item.amount);
                                const ImVec2 tSz = calcTextSize(mathFont, kCanvasMicroFontSize, amtText);
                                const float chipW = iconSz + 2.0f + tSz.x + 6.0f;
                                if (curX + chipW > rMax.x && curX > rMin.x) break;
                                const ImVec2 cMin(curX, rMidY - 8.5f);
                                const ImVec2 cMax(std::min(rMax.x, curX + chipW), rMidY + 8.5f);
                                dl->AddRectFilled(cMin, cMax, toU32Alpha(pal.frameBg, nodeBaseAlpha), 3.0f);
                                if (const Resource* sRes = gameDataRef.findResource(item.resource)) {
                                    const ImU32 tint = IM_COL32(255, 255, 255, static_cast<int>(nodeBaseAlpha * 255.0f));
                                    dl->AddImage(
                                        IconCache::instance().getResourceIcon(m_iconPackageId, *sRes),
                                        ImVec2(cMin.x + 2.0f, rMidY - iconSz * 0.5f),
                                        ImVec2(cMin.x + 2.0f + iconSz, rMidY + iconSz * 0.5f),
                                        ImVec2(0, 0), ImVec2(1, 1), tint);
                                }
                                dl->AddText(mathFont, kCanvasMicroFontSize,
                                            ImVec2(cMin.x + 2.0f + iconSz + 2.0f, rMidY - tSz.y * 0.5f),
                                            toU32Alpha(pal.textPrimary, nodeBaseAlpha), amtText.c_str());
                                if (canvasHoverAllowed && !isDraggingNode && ImGui::IsMouseHoveringRect(cMin, cMax)) {
                                    nodeDeferredTip = buildSetupChipTooltip(gameDataRef, item);
                                }
                                curX = cMax.x + 4.0f;
                            }
                            break;
                        }
                        case gamedata::NodeViewRowKind::Text: {
                            if (!dl) break;
                            const ImVec2 valSz = calcTextSize(mathFont, kCanvasMicroFontSize + 1.0f, row.text);
                            if (row.label.empty()) {
                                const std::string truncText = truncateForFont(uiFont, kCanvasMicroFontSize + 1.0f, row.text, rW);
                                const ImVec2 tSz = calcTextSize(uiFont, kCanvasMicroFontSize + 1.0f, truncText);
                                dl->AddText(uiFont, kCanvasMicroFontSize + 1.0f,
                                            ImVec2(rMin.x, rMidY - tSz.y * 0.5f),
                                            toU32Alpha(pal.textPrimary, nodeBaseAlpha), truncText.c_str());
                            } else {
                                const float lblBudget = std::max(0.0f, rW - valSz.x - 4.0f);
                                const std::string truncLbl = truncateForFont(uiFont, kCanvasMicroFontSize + 1.0f, row.label, lblBudget);
                                const ImVec2 lblSz = calcTextSize(uiFont, kCanvasMicroFontSize + 1.0f, truncLbl);
                                dl->AddText(uiFont, kCanvasMicroFontSize + 1.0f,
                                            ImVec2(rMin.x, rMidY - lblSz.y * 0.5f),
                                            toU32Alpha(pal.textMuted, nodeBaseAlpha), truncLbl.c_str());
                                dl->AddText(mathFont, kCanvasMicroFontSize + 1.0f,
                                            ImVec2(rMax.x - valSz.x, rMidY - valSz.y * 0.5f),
                                            toU32Alpha(pal.textPrimary, nodeBaseAlpha), row.text.c_str());
                            }
                            break;
                        }
                    }
                    if (!node) break;
                }

                if (pushedBodyWidgetScope) {
                    if (nodeBaseAlpha < 0.999f) {
                        ImGui::PopStyleVar();
                    }
                    ImGui::PopStyleVar(2);
                    ImGui::PopID();
                }
            }
        }

        // Pin outer group to exact deterministic layout size; EndNode measures overflow only (D-UI-14)
        ImGui::SetCursorScreenPos(nodeOrigin);
        ImGui::Dummy(ImVec2(layout.size.x, layout.size.y));

        ImVec2 measuredSize(0.0f, 0.0f);
        ed::EndNode(&measuredSize);
        if (measuredSize.x > layout.size.x + 1.5f || measuredSize.y > layout.size.y + 1.5f) {
            VLOG(1) << "Node " << nodeData << " measured content (" << measuredSize.x << "x" << measuredSize.y
                    << ") exceeded deterministic layout (" << layout.size.x << "x" << layout.size.y << ")";
        }

        ed::PopStyleColor(2);

        if (canvasHoverAllowed && deferredTooltip.empty() && node) {
            if (!nodeDeferredTip.empty()) {
                deferredTooltip = std::move(nodeDeferredTip);
            } else if (ed::GetHoveredNode() == nodeId && !m_activeParamEdit.active && !ImGui::IsAnyItemActive()) {
                deferredTooltip = buildNodeTooltipText(*node, nodeEval, nodeMetrics);
            }
        }
    }

    // ------------------------------------------------------------------------
    // Subgraph Cards on Active Canvas (Subgraphs spec §4.2)
    // ------------------------------------------------------------------------
    for (uint64_t sgId : subgraphsToRegister) {
        Subgraph* sg = m_graph->getSubgraph(sgId);
        const SubgraphCardView* card = findCachedSubgraphCardView(sgId);
        if (!sg || !card) continue;

        const NodeLayout layout = computeSubgraphCardLayout(*card, density);
        if (std::abs(sg->size.x - layout.size.x) > 0.5f ||
            std::abs(sg->size.y - layout.size.y) > 0.5f) {
            sg->size = layout.size;
            m_quadtreeNeedsRebuild = true;
        }

        const ImVec4 accentCol = theme::resolveSubgraphAccentColor(pal, sg->accent_color);
        const bool effectivelyMuted = card->is_effectively_muted || card->all_descendants_muted;

        // Extended ADD-6 compatible-pin & card-body dimming for Subgraph Cards (Subgraphs spec §5.1)
        const bool isDragSourceCard = isDraggingWire &&
            (dragPinKind == IdUtils::PinIdKind::ProxyPin) &&
            (sg->id == dragSourceSubgraphId);
        const bool cardCanAcceptBodyDrop = isDraggingWire && !isDragSourceCard &&
            subgraphHasCompatibleInnerPort(*m_graph, sg->id, dragResourceKey,
                                           /*wantInput=*/!dragIsInput, /*excludeNodeId=*/dragNodeId);
        const bool cardIsCompatibleForDrag = !isDraggingWire || isDragSourceCard || cardCanAcceptBodyDrop;
        const float cardDragAlpha = cardIsCompatibleForDrag ? 1.0f : 0.55f;
        const float cardMuteAlpha = effectivelyMuted ? 0.55f : 1.0f;
        const float cardBaseAlpha = cardMuteAlpha * cardDragAlpha;

        ImVec4 cardBg = pal.subgraphBg;
        if (effectivelyMuted) {
            cardBg.w *= 0.55f;
        }
        cardBg.w *= cardDragAlpha;

        ImVec4 cardBorder = pal.subgraphBorder;
        if (cardCanAcceptBodyDrop) {
            cardBorder = pal.pinCompatGlow;
        } else if (card->health == SubgraphHealth::Error) {
            cardBorder = pal.statusError;
        } else if (card->health == SubgraphHealth::Bottleneck) {
            cardBorder = pal.statusBottleneck;
        } else if (card->health == SubgraphHealth::Warning) {
            cardBorder = pal.statusWarning;
        } else if (card->health == SubgraphHealth::Muted || effectivelyMuted) {
            cardBorder = ImVec4(pal.statusMuted.x, pal.statusMuted.y, pal.statusMuted.z, 0.72f);
        } else if (!sg->accent_color.empty()) {
            cardBorder = ImVec4(
                pal.subgraphBorder.x * 0.45f + accentCol.x * 0.55f,
                pal.subgraphBorder.y * 0.45f + accentCol.y * 0.55f,
                pal.subgraphBorder.z * 0.45f + accentCol.z * 0.55f,
                1.0f);
        }
        cardBorder.w *= cardDragAlpha;

        const ImU32 cardFillOpaqueU32 = ImGui::ColorConvertFloat4ToU32(ImVec4(cardBg.x, cardBg.y, cardBg.z, 1.0f));
        const ed::NodeId edSgNodeId = IdUtils::toSubgraphNodeId(sg->id);
        const ImVec2 cardOrigin(std::floor(sg->position.x), std::floor(sg->position.y));
        const ImVec2 cardSize(std::floor(layout.size.x), std::floor(layout.size.y));

        ed::PushStyleColor(ed::StyleColor_NodeBg, cardBg);
        ed::PushStyleColor(ed::StyleColor_NodeBorder, cardBorder);
        ed::BeginNode(edSgNodeId, cardOrigin, cardSize);

        ImDrawList* dl = ImGui::GetWindowDrawList();
        const bool hasInGlyph = subgraphSideHasConstraintGlyph(*card, true);
        const bool hasOutGlyph = subgraphSideHasConstraintGlyph(*card, false);

        auto drawResolvedSubgraphIcon = [&](const ImVec2& iMin, const ImVec2& iMax, float alphaScale) {
            if (!dl) return;
            const ImU32 tint = IM_COL32(255, 255, 255, static_cast<int>(std::round(alphaScale * 255.0f)));
            if (card->resolved_icon_kind == SubgraphIconKind::Resource && !card->resolved_icon_id.empty()) {
                if (const Resource* res = gameDataRef.findResource(card->resolved_icon_id)) {
                    dl->AddImage(IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                                 iMin, iMax, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), tint);
                    return;
                }
            } else if (card->resolved_icon_kind == SubgraphIconKind::Machine && !card->resolved_icon_id.empty()) {
                if (const Machine* mach = gameDataRef.findMachine(card->resolved_icon_id)) {
                    dl->AddImage(IconCache::instance().getMachineIcon(m_iconPackageId, *mach),
                                 iMin, iMax, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), tint);
                    return;
                }
            }
            const ImVec2 center((iMin.x + iMax.x) * 0.5f, (iMin.y + iMax.y) * 0.5f);
            const float glyphSz = std::min(iMax.x - iMin.x, iMax.y - iMin.y);
            ui_icons::drawSubgraphGlyph(dl, center, glyphSz * 0.90f, toU32Alpha(accentCol, alphaScale),
                                        glyphSz >= 24.0f ? 1.8f : 1.4f);
        };

        auto drawProxyPinRow = [&](const ProxyPinView& pin, const Rect& rowRect, bool isInput, bool showLabel) {
            const uint64_t internId = m_subgraphHandles.internProxyPin(
                ProxyPinHandleKey{sg->id, pin.is_output, pin.resource_key});
            const ed::PinId edPin = IdUtils::toProxyPinId(internId);
            const bool sideHasGlyph = isInput ? hasInGlyph : hasOutGlyph;
            const PinRowGeometry g = computePinRowGeometry(rowRect, isInput, layout.size.x, showLabel, sideHasGlyph);
            const ImVec2 socketPos(cardOrigin.x + g.socketCenter.x, cardOrigin.y + g.socketCenter.y);
            const ImVec2 hitMin(cardOrigin.x + g.hitRect.min.x, cardOrigin.y + g.hitRect.min.y);
            const ImVec2 hitMax(cardOrigin.x + g.hitRect.max.x, cardOrigin.y + g.hitRect.max.y);

            ed::BeginPin(edPin, isInput ? ed::PinKind::Input : ed::PinKind::Output);
            ed::PinRect(hitMin, hitMax);
            ed::PinPivotRect(socketPos, socketPos);

            if (!useSimplifiedCardLod && dl) {
                const Resource* resPtr = gameDataRef.findResource(pin.resource_key);
                const PinVisualState vis = resolveProxyPinVisualState(pin);
                PinDragHighlight proxyDragHL = PinDragHighlight::Neutral;
                if (isDraggingWire) {
                    if (edPin == activeCreateEdPin) {
                        proxyDragHL = PinDragHighlight::SourcePin;
                    } else if (cardCanAcceptBodyDrop &&
                               pin.resource_key == dragResourceKey &&
                               (pin.is_output == dragIsInput)) {
                        proxyDragHL = PinDragHighlight::Compatible;
                    } else {
                        proxyDragHL = PinDragHighlight::Incompatible;
                    }
                }
                const float pinAlpha = cardMuteAlpha *
                    (proxyDragHL == PinDragHighlight::Incompatible ? 0.25f : 1.0f);

                ImVec4 socketCol = pal.pinWiredNeutral;
                if (vis.accent != PinStatusAccent::None) {
                    socketCol = accentColorFor(vis.accent);
                } else if (resPtr && !resPtr->kind.empty()) {
                    if (const auto* rkDef = gameDataRef.findResourceKind(resPtr->kind);
                        rkDef && !rkDef->color.empty()) {
                        ImVec4 kindCol;
                        if (ui_icons::parseHexColor(rkDef->color, kindCol)) {
                            socketCol = kindCol;
                        }
                    }
                }

                if (proxyDragHL == PinDragHighlight::Compatible) {
                    dl->AddCircleFilled(socketPos, NodeLayoutMetrics::kPinSocketRadius + 2.5f,
                                        toU32Alpha(pal.pinCompatGlow, 0.24f), 16);
                    dl->AddCircle(socketPos, NodeLayoutMetrics::kPinSocketRadius + 3.5f,
                                  toU32Alpha(pal.pinCompatGlow, 0.95f), 18, 2.0f);
                }

                // 1. Outer edge socket
                ui_icons::drawPinSocket(
                    dl, socketPos, NodeLayoutMetrics::kPinSocketRadius, vis.socket_shape,
                    toU32Alpha(socketCol, pinAlpha), cardFillOpaqueU32, 1.6f);

                // 2. 2px outer status accent strip
                if (vis.accent != PinStatusAccent::None) {
                    dl->AddRectFilled(
                        ImVec2(cardOrigin.x + g.accentRect.min.x, cardOrigin.y + g.accentRect.min.y),
                        ImVec2(cardOrigin.x + g.accentRect.max.x, cardOrigin.y + g.accentRect.max.y),
                        toU32Alpha(accentColorFor(vis.accent), pinAlpha), 1.0f);
                }

                // 3. 1.5px padded framed resource icon slot
                const ImVec2 frameMin(cardOrigin.x + g.iconFrameRect.min.x, cardOrigin.y + g.iconFrameRect.min.y);
                const ImVec2 frameMax(cardOrigin.x + g.iconFrameRect.max.x, cardOrigin.y + g.iconFrameRect.max.y);
                const ImVec2 iconMin(cardOrigin.x + g.iconInnerRect.min.x, cardOrigin.y + g.iconInnerRect.min.y);
                const ImVec2 iconMax(cardOrigin.x + g.iconInnerRect.max.x, cardOrigin.y + g.iconInnerRect.max.y);
                const ImVec4 frameBgCol = pal.isDark ? ImVec4(0.11f, 0.11f, 0.13f, 0.80f)
                                                     : ImVec4(0.95f, 0.96f, 0.98f, 0.90f);
                const ImVec4 frameBorderCol = (vis.accent != PinStatusAccent::None)
                    ? accentColorFor(vis.accent)
                    : pal.pinIconFrameNeutral;
                dl->AddRectFilled(frameMin, frameMax, toU32Alpha(frameBgCol, pinAlpha), 2.5f);
                if (resPtr != nullptr) {
                    const ImTextureID resTex = IconCache::instance().getResourceIcon(m_iconPackageId, *resPtr);
                    const ImU32 imgTint = IM_COL32(255, 255, 255, static_cast<int>(std::round(pinAlpha * 255.0f)));
                    dl->AddImage(resTex, iconMin, iconMax, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), imgTint);
                } else {
                    const ImVec2 qSz = calcTextSize(uiFont, kCanvasUiFontSize, "?");
                    dl->AddText(uiFont, kCanvasUiFontSize,
                                ImVec2(iconMin.x + (iconMax.x - iconMin.x - qSz.x) * 0.5f,
                                       iconMin.y + (iconMax.y - iconMin.y - qSz.y) * 0.5f),
                                toU32Alpha(pal.statusError, pinAlpha), "?");
                }
                dl->AddRect(frameMin, frameMax, toU32Alpha(frameBorderCol, pinAlpha), 2.5f, 0, 1.0f);

                // 4. Vector constraint glyph
                if (vis.constraint_glyph != ConstraintGlyphKind::None) {
                    const ImVec2 glyphPos(cardOrigin.x + g.glyphCenter.x, cardOrigin.y + g.glyphCenter.y);
                    ui_icons::drawConstraintGlyph(
                        dl, glyphPos, NodeLayoutMetrics::kPinGlyphSize, vis.constraint_glyph,
                        toU32Alpha(glyphColorFor(vis), pinAlpha),
                        vis.is_bottlenecked, toU32Alpha(pal.statusBottleneck, pinAlpha));
                }

                // 5. Detailed mode resource name
                if (showLabel && g.labelRect.width() > 6.0f) {
                    const std::string resName = resPtr ? resPtr->name : pin.resource_key;
                    const std::string labelText = truncateForFont(uiFont, kCanvasUiFontSize, resName, g.labelRect.width());
                    const ImVec2 textSz = calcTextSize(uiFont, kCanvasUiFontSize, labelText);
                    const float tx = isInput
                        ? (cardOrigin.x + g.labelRect.min.x)
                        : (cardOrigin.x + g.labelRect.max.x - textSz.x);
                    const float ty = cardOrigin.y + g.labelRect.min.y +
                                     (g.labelRect.height() - textSz.y) * 0.5f;
                    dl->AddText(uiFont, kCanvasUiFontSize, ImVec2(tx, ty),
                                toU32Alpha(pal.textPrimary, pinAlpha), labelText.c_str());
                }

                // Queue floating outside proxy pin rate pill (Subgraphs spec §4.2)
                if (showOutsidePinPills && vis.show_outside_label) {
                    OutsidePinPill pill;
                    pill.socketPos = socketPos;
                    pill.isInput = isInput;
                    pill.alpha = pinAlpha;
                    const bool hasOpenOrStub = pin.has_unwired_ports || pin.has_stub_terminals;
                    const bool mixed = pin.has_crossing_wires && hasOpenOrStub;
                    const bool stubOnly = !pin.has_crossing_wires && !pin.has_unwired_ports && pin.has_stub_terminals;
                    const double openAndStubRate = pin.unwired_rate + pin.stub_rate;
                    if (vis.is_bottlenecked) {
                        const double totalRate = pin.wired_rate + openAndStubRate;
                        pill.text = formatResourceValueWithUnit(*m_graph, pin.resource_key, totalRate);
                        pill.accentColor = pal.statusBottleneck;
                        pill.showSaturationBar = (vis.saturation >= 0.0);
                        pill.saturation = static_cast<float>(std::clamp(vis.saturation, 0.0, 1.0));
                    } else if (vis.has_excess) {
                        pill.text = "+" + formatResourceValueWithUnit(*m_graph, pin.resource_key, pin.excess_rate);
                        pill.accentColor = pal.pinExcess;
                    } else if (mixed) {
                        pill.text = "+" + formatResourceValueWithUnit(*m_graph, pin.resource_key, openAndStubRate);
                        pill.accentColor = (!pin.has_unwired_ports && pin.has_stub_terminals)
                            ? (isInput ? pal.terminalSourceAccent : pal.terminalSinkAccent)
                            : (isInput ? pal.pinUnconnectedInput : pal.pinUnconnectedOutput);
                    } else if (stubOnly) {
                        pill.text = formatResourceValueWithUnit(*m_graph, pin.resource_key, pin.stub_rate);
                        pill.accentColor = isInput ? pal.terminalSourceAccent : pal.terminalSinkAccent;
                    } else {
                        pill.text = formatResourceValueWithUnit(*m_graph, pin.resource_key, openAndStubRate);
                        pill.accentColor = isInput ? pal.pinUnconnectedInput : pal.pinUnconnectedOutput;
                    }
                    outsidePills.push_back(std::move(pill));
                }
            }

            ed::EndPin();

            if (!useSimplifiedCardLod && canvasHoverAllowed) {
                const bool pinHovered = (ed::GetHoveredPin() == edPin) ||
                                        (!isDraggingNode && ImGui::IsMouseHoveringRect(hitMin, hitMax));
                if (pinHovered) {
                    deferredTooltip = buildProxyPinTooltipText(*sg, pin);
                }
            }
        };

        // Register proxy pins in both normal and simplified zoom LOD so links stay anchored
        const size_t inCount = std::min(card->input_pins.size(), layout.inputPinRects.size());
        for (size_t i = 0; i < inCount; ++i) {
            drawProxyPinRow(card->input_pins[i], layout.inputPinRects[i], /*isInput=*/true, layout.showResourceNames);
        }
        const size_t outCount = std::min(card->output_pins.size(), layout.outputPinRects.size());
        for (size_t i = 0; i < outCount; ++i) {
            drawProxyPinRow(card->output_pins[i], layout.outputPinRects[i], /*isInput=*/false, layout.showResourceNames);
        }

        if (useSimplifiedCardLod && dl) {
            // Simplified silhouette LOD (< 22% zoom): accent fill + border + optional centered icon (no text)
            const ImVec2 cMin = cardOrigin;
            const ImVec2 cMax(cardOrigin.x + layout.size.x, cardOrigin.y + layout.size.y);
            dl->AddRectFilled(cMin, cMax, toU32Alpha(accentCol, 0.24f * cardBaseAlpha), 5.0f);
            dl->AddRect(cMin, cMax, toU32Alpha(accentCol, 0.90f * cardBaseAlpha), 5.0f, 0, 2.0f);
            if (showSilhouetteIcons) {
                const float iconSz = std::clamp(std::min(layout.size.x, layout.size.y) * 0.45f, 20.0f, 44.0f);
                const ImVec2 iMin(cMin.x + (layout.size.x - iconSz) * 0.5f,
                                  cMin.y + (layout.size.y - iconSz) * 0.5f);
                const ImVec2 iMax(iMin.x + iconSz, iMin.y + iconSz);
                drawResolvedSubgraphIcon(iMin, iMax, cardBaseAlpha);
            }
        } else if (dl) {
            // 1. Subgraph Header (always shown across Minimal / Default / Detailed, §4.2)
            if (layout.showHeader) {
                const float borderW = ed::GetStyle().NodeBorderWidth;
                const float borderInset = 0.5f + 0.5f * borderW;
                const float innerRounding = std::max(0.0f, ed::GetStyle().NodeRounding - 0.5f * borderW);
                const ImVec2 hdrMin(cardOrigin.x + layout.headerRect.min.x, cardOrigin.y + layout.headerRect.min.y);
                const ImVec2 hdrMax(cardOrigin.x + layout.headerRect.max.x, cardOrigin.y + layout.headerRect.max.y);
                const float hdrMidY = (hdrMin.y + hdrMax.y) * 0.5f;

                const ImVec2 hdrFillMin(hdrMin.x + borderInset, hdrMin.y + borderInset);
                const ImVec2 hdrFillMax(hdrMax.x - borderInset, hdrMax.y);
                dl->AddRectFilled(hdrFillMin, hdrFillMax, toU32Alpha(pal.subgraphHeaderBg, cardBaseAlpha),
                                  innerRounding, ImDrawFlags_RoundCornersTop);
                dl->AddRectFilled(hdrFillMin, hdrFillMax,
                                  toU32Alpha(accentCol, (pal.isDark ? 0.18f : 0.12f) * cardBaseAlpha),
                                  innerRounding, ImDrawFlags_RoundCornersTop);
                dl->AddRectFilled(ImVec2(hdrMin.x + borderInset, hdrMax.y),
                                  ImVec2(hdrMax.x - borderInset, hdrMax.y + 1.0f),
                                  toU32Alpha(accentCol, (pal.isDark ? 0.55f : 0.50f) * cardBaseAlpha));

                // Left header icon (15px inside 22px header)
                constexpr float kHdrIconSz = 15.0f;
                const float iconLeft = hdrMin.x + 6.0f;
                drawResolvedSubgraphIcon(
                    ImVec2(iconLeft, hdrMidY - kHdrIconSz * 0.5f),
                    ImVec2(iconLeft + kHdrIconSz, hdrMidY + kHdrIconSz * 0.5f),
                    cardBaseAlpha);

                // Right-to-left: container layers badge + optional MUTED pill or health dot
                float rightCursor = hdrMax.x - 5.0f;
                constexpr float kBadgeSz = 12.0f;
                ui_icons::drawSubgraphGlyph(
                    dl, ImVec2(rightCursor - kBadgeSz * 0.5f, hdrMidY), kBadgeSz,
                    toU32Alpha(accentCol, 0.85f * cardBaseAlpha), 1.25f);
                rightCursor -= (kBadgeSz + 4.0f);

                if (card->is_effectively_muted) {
                    const std::string mLbl = "MUTED";
                    const ImVec2 tSz = calcTextSize(uiFont, kCanvasMicroFontSize, mLbl);
                    const float pillW = tSz.x + 8.0f;
                    const float pillH = std::min(16.0f, tSz.y + 3.0f);
                    if (rightCursor - pillW >= iconLeft + kHdrIconSz + 28.0f) {
                        const ImVec2 pMin(rightCursor - pillW, hdrMidY - pillH * 0.5f);
                        const ImVec2 pMax(rightCursor, hdrMidY + pillH * 0.5f);
                        dl->AddRectFilled(pMin, pMax,
                                          toU32Alpha(ImVec4(pal.statusMuted.x, pal.statusMuted.y, pal.statusMuted.z, 0.25f),
                                                     cardBaseAlpha), 3.0f);
                        dl->AddText(uiFont, kCanvasMicroFontSize,
                                    ImVec2(pMin.x + 4.0f, hdrMidY - tSz.y * 0.5f),
                                    toU32Alpha(pal.textMuted, cardBaseAlpha), mLbl.c_str());
                        rightCursor = pMin.x - 4.0f;
                    }
                } else if (card->health == SubgraphHealth::Error ||
                           card->health == SubgraphHealth::Bottleneck ||
                           card->health == SubgraphHealth::Warning) {
                    const ImVec4 dotCol = subgraphHealthColor(pal, card->health);
                    ui_icons::drawStatusDot(dl, ImVec2(rightCursor - 3.5f, hdrMidY), 3.4f,
                                            toU32Alpha(dotCol, cardBaseAlpha));
                    rightCursor -= 10.0f;
                }

                // Truncated subgraph name
                const float titleLeft = iconLeft + kHdrIconSz + 4.0f;
                const float titleAvailW = std::max(0.0f, rightCursor - titleLeft);
                if (titleAvailW > 8.0f) {
                    const std::string displayName = sg->name.empty()
                        ? ("Subgraph " + std::to_string(sg->id))
                        : sg->name;
                    const std::string truncName = truncateForFont(uiFont, kCanvasUiFontSize, displayName, titleAvailW);
                    const ImVec2 tSz = calcTextSize(uiFont, kCanvasUiFontSize, truncName);
                    dl->AddText(uiFont, kCanvasUiFontSize,
                                ImVec2(titleLeft, hdrMidY - tSz.y * 0.5f),
                                toU32Alpha(pal.textPrimary, cardBaseAlpha), truncName.c_str());
                }
            }

            // 2. Middle Column: Icon + Count/Badge + Subtitle + Compact Default Metrics
            const ImVec2 iconMin(cardOrigin.x + layout.machineIconRect.min.x,
                                 cardOrigin.y + layout.machineIconRect.min.y);
            const ImVec2 iconMax(cardOrigin.x + layout.machineIconRect.max.x,
                                 cardOrigin.y + layout.machineIconRect.max.y);
            if (card->resolved_icon_kind == SubgraphIconKind::Auto) {
                dl->AddRectFilled(iconMin, iconMax,
                                  toU32Alpha(accentCol, (pal.isDark ? 0.14f : 0.10f) * cardBaseAlpha), 5.0f);
                dl->AddRect(iconMin, iconMax, toU32Alpha(accentCol, 0.45f * cardBaseAlpha), 5.0f, 0, 1.0f);
            }
            drawResolvedSubgraphIcon(iconMin, iconMax, cardBaseAlpha);

            const size_t totalNodesCount = card->total_recipe_nodes + card->total_virtual_terminals;
            const bool isEmptySubgraph = (totalNodesCount == 0 && card->total_nested_subgraphs == 0);

            // Node count summary line (omits cross-tier total_machines sum)
            {
                const ImVec2 mcMin(cardOrigin.x + layout.machineCountRect.min.x,
                                   cardOrigin.y + layout.machineCountRect.min.y);
                const float mcW = layout.machineCountRect.width();
                const float mcMidY = cardOrigin.y + (layout.machineCountRect.min.y + layout.machineCountRect.max.y) * 0.5f;
                std::string countText;
                ImVec4 countCol = pal.textPrimary;
                ImFont* countFont = uiFont;
                float countFontSize = kCanvasMicroFontSize + 0.5f;

                if (isEmptySubgraph) {
                    countText = "(Empty)";
                    countCol = pal.textMuted;
                    countFontSize = kCanvasMicroFontSize;
                } else {
                    if (density == NodeDensity::Minimal) {
                        countFontSize = kCanvasMicroFontSize;
                    }
                    countText = std::to_string(totalNodesCount) +
                                (totalNodesCount == 1 ? " node" : " nodes");
                    if (card->total_nested_subgraphs > 0) {
                        countText += " · " + std::to_string(card->total_nested_subgraphs) + " sub";
                    }
                }

                const std::string truncCount = truncateForFont(countFont, countFontSize, countText, mcW - 2.0f);
                const ImVec2 cSz = calcTextSize(countFont, countFontSize, truncCount);
                dl->AddText(countFont, countFontSize,
                            ImVec2(mcMin.x + std::max(0.0f, (mcW - cSz.x) * 0.5f), mcMidY - cSz.y * 0.5f),
                            toU32Alpha(countCol, cardBaseAlpha), truncCount.c_str());
            }

            // Compact Default-density primary metrics in middle column (up to 2)
            const size_t midMetricCount = std::min(layout.middleMetricRects.size(), card->summary_metrics.size());
            for (size_t i = 0; i < midMetricCount; ++i) {
                const auto& mt = card->summary_metrics[i];
                if (!mt.has_value) continue;
                const auto* mdef = gameDataRef.findMetric(mt.metric_id);
                if (!mdef) continue;
                const Rect& mRect = layout.middleMetricRects[i];
                const std::string valStr = formatMetricValueString(*mdef, mt.value, *m_graph);
                const std::string truncVal = truncateForFont(mathFont, kCanvasMicroFontSize, valStr, mRect.width() - 2.0f);
                const ImVec2 vSz = calcTextSize(mathFont, kCanvasMicroFontSize, truncVal);
                const float mMidY = cardOrigin.y + (mRect.min.y + mRect.max.y) * 0.5f;
                dl->AddText(mathFont, kCanvasMicroFontSize,
                            ImVec2(cardOrigin.x + mRect.min.x + std::max(0.0f, (mRect.width() - vSz.x) * 0.5f),
                                   mMidY - vSz.y * 0.5f),
                            toU32Alpha(pal.textMuted, cardBaseAlpha), truncVal.c_str());
            }

            // 3. Detailed Footer Band: all totals-display metrics
            if (layout.showBodyExtras && layout.footerRect.height() > 0.0f && !layout.bodyRowRects.empty()) {
                const float borderW = ed::GetStyle().NodeBorderWidth;
                const float borderInset = 0.5f + 0.5f * borderW;
                const float innerRounding = std::max(0.0f, ed::GetStyle().NodeRounding - 0.5f * borderW);
                const ImVec2 fMin(cardOrigin.x + layout.footerRect.min.x, cardOrigin.y + layout.footerRect.min.y);
                const ImVec2 fMax(cardOrigin.x + layout.footerRect.max.x, cardOrigin.y + layout.footerRect.max.y);
                dl->AddRectFilled(
                    ImVec2(fMin.x + borderInset, fMin.y + 1.0f),
                    ImVec2(fMax.x - borderInset, fMax.y - borderInset),
                    toU32Alpha(pal.subgraphHeaderBg, 0.50f * cardBaseAlpha),
                    innerRounding, ImDrawFlags_RoundCornersBottom);
                dl->AddRectFilled(
                    ImVec2(fMin.x + borderInset, fMin.y),
                    ImVec2(fMax.x - borderInset, fMin.y + 1.0f),
                    toU32Alpha(pal.border, cardBaseAlpha));

                const size_t footerCount = std::min(layout.bodyRowRects.size(), card->summary_metrics.size());
                for (size_t i = 0; i < footerCount; ++i) {
                    const auto& mt = card->summary_metrics[i];
                    if (!mt.has_value) continue;
                    const auto* mdef = gameDataRef.findMetric(mt.metric_id);
                    if (!mdef) continue;
                    const Rect& rRect = layout.bodyRowRects[i];
                    const ImVec2 rMin(cardOrigin.x + rRect.min.x, cardOrigin.y + rRect.min.y);
                    const ImVec2 rMax(cardOrigin.x + rRect.max.x, cardOrigin.y + rRect.max.y);
                    const float rMidY = (rMin.y + rMax.y) * 0.5f;
                    const std::string mLabel = !mdef->label.empty() ? mdef->label : mdef->id;
                    const std::string valStr = formatMetricValueString(*mdef, mt.value, *m_graph);
                    const ImVec2 valSz = calcTextSize(mathFont, kCanvasMicroFontSize + 1.0f, valStr);
                    const float lblBudget = std::max(0.0f, rRect.width() - valSz.x - 4.0f);
                    const std::string truncLbl = truncateForFont(uiFont, kCanvasMicroFontSize + 1.0f, mLabel, lblBudget);
                    const ImVec2 lblSz = calcTextSize(uiFont, kCanvasMicroFontSize + 1.0f, truncLbl);
                    dl->AddText(uiFont, kCanvasMicroFontSize + 1.0f,
                                ImVec2(rMin.x, rMidY - lblSz.y * 0.5f),
                                toU32Alpha(pal.textMuted, cardBaseAlpha), truncLbl.c_str());
                    dl->AddText(mathFont, kCanvasMicroFontSize + 1.0f,
                                ImVec2(rMax.x - valSz.x, rMidY - valSz.y * 0.5f),
                                toU32Alpha(pal.textPrimary, cardBaseAlpha), valStr.c_str());
                }
            }
        }

        ImGui::SetCursorScreenPos(cardOrigin);
        ImGui::Dummy(ImVec2(layout.size.x, layout.size.y));
        ed::EndNode();
        ed::PopStyleColor(2);

        if (canvasHoverAllowed && deferredTooltip.empty() &&
            ed::GetHoveredNode() == edSgNodeId && !m_activeParamEdit.active && !ImGui::IsAnyItemActive()) {
            deferredTooltip = buildSubgraphCardTooltipText(*sg, *card);
        }
    }

    // ------------------------------------------------------------------------
    // Boundary Portal Cards on Active Canvas (Subgraphs spec §4.3)
    // ------------------------------------------------------------------------
    for (uint64_t peerPortId : portalsToRegister) {
        const BoundaryPortalView* portal = findCachedPortalView(peerPortId);
        if (!portal) continue;

        const NodeLayout layout = computePortalCardLayout(*portal, density);
        const bool portalPinIsInput = !portal->is_incoming;
        const ed::PinId edPortalPin = IdUtils::toPortalPinId(portal->peer_port_id);
        PinDragHighlight portalDragHL = PinDragHighlight::Neutral;
        if (isDraggingWire) {
            if (edPortalPin == activeCreateEdPin) {
                portalDragHL = PinDragHighlight::SourcePin;
            } else if (portal->resource_key == dragResourceKey && portalPinIsInput != dragIsInput) {
                bool validCompat = false;
                if (dragPinKind == IdUtils::PinIdKind::RealPin || dragPinKind == IdUtils::PinIdKind::PortalPin) {
                    const uint64_t fromP = dragIsInput ? portal->peer_port_id : dragPinId;
                    const uint64_t toP = dragIsInput ? dragPinId : portal->peer_port_id;
                    validCompat = m_graph->isValidConnection(fromP, toP);
                } else if (dragPinKind == IdUtils::PinIdKind::ProxyPin) {
                    validCompat = subgraphHasCompatibleInnerPort(
                        *m_graph, dragSourceSubgraphId, dragResourceKey,
                        /*wantInput=*/dragIsInput, /*excludeNodeId=*/portal->peer_node_id);
                }
                portalDragHL = validCompat ? PinDragHighlight::Compatible : PinDragHighlight::Incompatible;
            } else {
                portalDragHL = PinDragHighlight::Incompatible;
            }
        }
        const float portalMuteAlpha = (portal->peer_muted || portal->aggregate_state == WireState::INACTIVE)
            ? 0.55f
            : 1.0f;
        const float portalDragAlpha = (portalDragHL == PinDragHighlight::Incompatible) ? 0.55f : 1.0f;
        const float portalAlpha = portalMuteAlpha * portalDragAlpha;
        const float portalPinAlpha = portalMuteAlpha *
            (portalDragHL == PinDragHighlight::Incompatible ? 0.25f : 1.0f);
        const ImVec4 accentCol = (portalDragHL == PinDragHighlight::Compatible)
            ? pal.pinCompatGlow
            : ((portal->aggregate_state == WireState::INVALID)
                   ? pal.statusError
                   : (portal->is_incoming ? pal.portalIncomingAccent : pal.portalOutgoingAccent));
        ImVec4 cardBg = pal.portalBg;
        cardBg.w *= portalAlpha;
        const ImU32 cardFillOpaqueU32 = ImGui::ColorConvertFloat4ToU32(ImVec4(cardBg.x, cardBg.y, cardBg.z, 1.0f));

        const ed::NodeId edPortalNodeId = IdUtils::toPortalNodeId(portal->peer_port_id);
        const ImVec2 cardOrigin(std::floor(portal->position.x), std::floor(portal->position.y));
        const ImVec2 cardSize(std::floor(layout.size.x), std::floor(layout.size.y));

        // Transparent NodeBorder so our custom dashed border renders cleanly (hover/select borders still show!)
        ed::PushStyleColor(ed::StyleColor_NodeBg, cardBg);
        ed::PushStyleColor(ed::StyleColor_NodeBorder, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
        ed::BeginNode(edPortalNodeId, cardOrigin, cardSize);

        ImDrawList* dl = ImGui::GetWindowDrawList();
        if (dl) {
            if (useSimplifiedCardLod) {
                dl->AddRect(cardOrigin, ImVec2(cardOrigin.x + layout.size.x, cardOrigin.y + layout.size.y),
                            toU32Alpha(accentCol, 0.80f * portalAlpha), 5.0f, 0, 1.5f);
                if (showSilhouetteIcons) {
                    const ImVec2 dirCenter(cardOrigin.x + layout.size.x * 0.5f,
                                           cardOrigin.y + layout.size.y * 0.5f);
                    ui_icons::drawPortalDirectionGlyph(
                        dl, dirCenter, std::min(layout.size.x, layout.size.y) * 0.50f,
                        portal->is_incoming, toU32Alpha(accentCol, portalAlpha), 1.6f);
                }
            } else {
                ui_icons::drawDashedRoundedRect(
                    dl, cardOrigin, ImVec2(cardOrigin.x + layout.size.x, cardOrigin.y + layout.size.y),
                    toU32Alpha(accentCol, 0.80f * portalAlpha), 5.0f, 1.35f, 5.0f, 3.5f);

                const ImVec2 dirCenter(
                    cardOrigin.x + (layout.terminalDirGlyphRect.min.x + layout.terminalDirGlyphRect.max.x) * 0.5f,
                    cardOrigin.y + (layout.terminalDirGlyphRect.min.y + layout.terminalDirGlyphRect.max.y) * 0.5f);
                ui_icons::drawPortalDirectionGlyph(
                    dl, dirCenter, layout.terminalDirGlyphRect.height() * 0.92f,
                    portal->is_incoming, toU32Alpha(accentCol, portalAlpha), 1.55f);

                if (layout.showResourceNames && layout.terminalLabelRect.width() > 6.0f) {
                    const std::string truncLabel = truncateForFont(
                        uiFont, kCanvasUiFontSize, portal->peer_label, layout.terminalLabelRect.width());
                    const ImVec2 tSz = calcTextSize(uiFont, kCanvasUiFontSize, truncLabel);
                    const float tx = portal->is_incoming
                        ? (cardOrigin.x + layout.terminalLabelRect.min.x)
                        : (cardOrigin.x + layout.terminalLabelRect.max.x - tSz.x);
                    const float ty = cardOrigin.y + layout.terminalLabelRect.min.y +
                                     (layout.terminalLabelRect.height() - tSz.y) * 0.5f;
                    dl->AddText(uiFont, kCanvasUiFontSize, ImVec2(tx, ty),
                                toU32Alpha(pal.textPrimary, portalAlpha), truncLabel.c_str());
                }
            }
        }

        // Single Boundary Portal Pin (output right for incoming left portal; input left for outgoing right portal)
        const Rect* pinRectPtr = portalPinIsInput
            ? (!layout.inputPinRects.empty() ? &layout.inputPinRects.front() : nullptr)
            : (!layout.outputPinRects.empty() ? &layout.outputPinRects.front() : nullptr);
        if (pinRectPtr) {
            const PinRowGeometry g = computePinRowGeometry(
                *pinRectPtr, portalPinIsInput, layout.size.x, /*showLabel=*/false, /*hasGlyphSpace=*/false);
            const ImVec2 socketPos(cardOrigin.x + g.socketCenter.x, cardOrigin.y + g.socketCenter.y);
            const ImVec2 hitMin(cardOrigin.x + g.hitRect.min.x, cardOrigin.y + g.hitRect.min.y);
            const ImVec2 hitMax(cardOrigin.x + g.hitRect.max.x, cardOrigin.y + g.hitRect.max.y);

            ed::BeginPin(edPortalPin, portalPinIsInput ? ed::PinKind::Input : ed::PinKind::Output);
            ed::PinRect(hitMin, hitMax);
            ed::PinPivotRect(socketPos, socketPos);

            if (!useSimplifiedCardLod && dl) {
                if (portalDragHL == PinDragHighlight::Compatible) {
                    dl->AddCircleFilled(socketPos, NodeLayoutMetrics::kPinSocketRadius + 2.5f,
                                        toU32Alpha(pal.pinCompatGlow, 0.24f), 16);
                    dl->AddCircle(socketPos, NodeLayoutMetrics::kPinSocketRadius + 3.5f,
                                  toU32Alpha(pal.pinCompatGlow, 0.95f), 18, 2.0f);
                }
                ui_icons::drawPinSocket(
                    dl, socketPos, NodeLayoutMetrics::kPinSocketRadius, PinSocketShape::FilledCircle,
                    toU32Alpha(accentCol, portalPinAlpha), cardFillOpaqueU32, 1.6f);

                const ImVec2 frameMin(cardOrigin.x + g.iconFrameRect.min.x, cardOrigin.y + g.iconFrameRect.min.y);
                const ImVec2 frameMax(cardOrigin.x + g.iconFrameRect.max.x, cardOrigin.y + g.iconFrameRect.max.y);
                const ImVec2 iconMin(cardOrigin.x + g.iconInnerRect.min.x, cardOrigin.y + g.iconInnerRect.min.y);
                const ImVec2 iconMax(cardOrigin.x + g.iconInnerRect.max.x, cardOrigin.y + g.iconInnerRect.max.y);
                const ImVec4 frameBgCol = pal.isDark ? ImVec4(0.11f, 0.11f, 0.13f, 0.80f)
                                                     : ImVec4(0.95f, 0.96f, 0.98f, 0.90f);
                dl->AddRectFilled(frameMin, frameMax, toU32Alpha(frameBgCol, portalPinAlpha), 2.5f);
                if (const Resource* resPtr = gameDataRef.findResource(portal->resource_key)) {
                    const ImTextureID resTex = IconCache::instance().getResourceIcon(m_iconPackageId, *resPtr);
                    const ImU32 imgTint = IM_COL32(255, 255, 255, static_cast<int>(std::round(portalPinAlpha * 255.0f)));
                    dl->AddImage(resTex, iconMin, iconMax, ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), imgTint);
                } else {
                    const ImVec2 qSz = calcTextSize(uiFont, kCanvasUiFontSize, "?");
                    dl->AddText(uiFont, kCanvasUiFontSize,
                                ImVec2(iconMin.x + (iconMax.x - iconMin.x - qSz.x) * 0.5f,
                                       iconMin.y + (iconMax.y - iconMin.y - qSz.y) * 0.5f),
                                toU32Alpha(pal.statusError, portalPinAlpha), "?");
                }
                dl->AddRect(frameMin, frameMax, toU32Alpha(accentCol, 0.70f * portalPinAlpha), 2.5f, 0, 1.0f);
            }

            ed::EndPin();
        }

        ImGui::SetCursorScreenPos(cardOrigin);
        ImGui::Dummy(ImVec2(layout.size.x, layout.size.y));
        ed::EndNode();
        ed::PopStyleColor(2);

        if (canvasHoverAllowed && deferredTooltip.empty() &&
            ed::GetHoveredNode() == edPortalNodeId && !m_activeParamEdit.active && !ImGui::IsAnyItemActive()) {
            deferredTooltip = buildPortalTooltipText(*portal);
        }
    }

    if (!ImGui::IsMouseDown(ImGuiMouseButton_Right)) {
        m_rightClickMachineCountNodeId = static_cast<uint64_t>(-1);
    }

    // ------------------------------------------------------------------------
    // Dedicated Canvas Overlay Pass (c_UserChannel_CanvasOverlay)
    // Renders floating outside pin pills and bottleneck cause halos
    // above all links and nodes without shifting any node card dimensions.
    // ------------------------------------------------------------------------
    if (ImDrawList* overlayDl = ed::GetCanvasOverlayDrawList()) {
        // 1. Floating outside pin labels (auto-hidden when zoomed out below 45% per REV-5)
        if (showOutsidePinPills && !outsidePills.empty()) {
            constexpr float kPillGapFromSocket = 7.0f;
            constexpr float kMaxPillH = NodeLayoutMetrics::kPinRowHeight - 2.0f; // <= 20px (zero vertical overlap)
            for (const auto& pill : outsidePills) {
                const ImVec2 tSz = calcTextSize(mathFont, kOutsidePillFontSize, pill.text);
                const float padX = 5.0f;
                const float extraBarH = pill.showSaturationBar ? 3.0f : 0.0f;
                const float pillW = tSz.x + padX * 2.0f;
                const float pillH = std::min(kMaxPillH, tSz.y + 4.0f + extraBarH);
                const float px = pill.isInput
                    ? (pill.socketPos.x - kPillGapFromSocket - pillW)
                    : (pill.socketPos.x + kPillGapFromSocket);
                const float py = pill.socketPos.y - pillH * 0.5f;
                const ImVec2 pMin(px, py);
                const ImVec2 pMax(px + pillW, py + pillH);

                overlayDl->AddRectFilled(pMin, pMax, toU32Alpha(pal.linkLabelBg, pill.alpha), 3.5f);
                overlayDl->AddRect(pMin, pMax, toU32Alpha(pill.accentColor, 0.85f * pill.alpha), 3.5f, 0, 1.0f);
                overlayDl->AddText(mathFont, kOutsidePillFontSize,
                                   ImVec2(pMin.x + padX, pMin.y + (pillH - extraBarH - tSz.y) * 0.5f),
                                   toU32Alpha(pill.accentColor, pill.alpha), pill.text.c_str());

                if (pill.showSaturationBar) {
                    const float barY0 = pMax.y - 2.5f;
                    const float barY1 = pMax.y - 0.5f;
                    const float barX0 = pMin.x + 2.0f;
                    const float barX1 = pMax.x - 2.0f;
                    overlayDl->AddRectFilled(ImVec2(barX0, barY0), ImVec2(barX1, barY1),
                                             toU32Alpha(pal.borderStrong, 0.70f * pill.alpha), 1.0f);
                    const float fillW = std::max(0.0f, (barX1 - barX0) * pill.saturation);
                    if (fillW > 0.5f) {
                        overlayDl->AddRectFilled(ImVec2(barX0, barY0), ImVec2(barX0 + fillW, barY1),
                                                 toU32Alpha(pal.statusBottleneck, pill.alpha), 1.0f);
                    }
                }
            }
        }

        // 2. Hover bottleneck root-cause highlight halos (#E5A93C active cap highlight)
        if (!hoveredBottleneckCauses.empty()) {
            const ImU32 haloOuter = toU32Alpha(pal.glyphLimitActive, 0.95f);
            const ImU32 haloFill = toU32Alpha(pal.glyphLimitActive, 0.22f);
            for (const auto& cause : hoveredBottleneckCauses) {
                if (cause.kind == FactorySolver::BottleneckCauseKind::PortCap ||
                    cause.kind == FactorySolver::BottleneckCauseKind::NoOverflow) {
                    if (auto it = renderedPinSockets.find(cause.port_id); it != renderedPinSockets.end()) {
                        overlayDl->AddCircleFilled(it->second, 10.0f, haloFill, 20);
                        overlayDl->AddCircle(it->second, 10.0f, haloOuter, 20, 2.2f);
                        overlayDl->AddCircle(it->second, 13.5f, toU32Alpha(pal.glyphLimitActive, 0.55f), 20, 1.2f);
                    }
                } else if (cause.kind == FactorySolver::BottleneckCauseKind::MachineCap) {
                    if (auto it = renderedMachineRects.find(cause.node_id); it != renderedMachineRects.end()) {
                        const ImVec2 hMin = it->second.Min - ImVec2(3.0f, 2.0f);
                        const ImVec2 hMax = it->second.Max + ImVec2(3.0f, 2.0f);
                        overlayDl->AddRectFilled(hMin, hMax, haloFill, 4.0f);
                        overlayDl->AddRect(hMin, hMax, haloOuter, 4.0f, 0, 2.0f);
                    }
                }
            }
        }
    }

    if (m_pendingBodyParamPopup.shouldOpen) {
        m_activeBodyParamPopup = m_pendingBodyParamPopup;
        m_pendingBodyParamPopup.shouldOpen = false;
        ed::Suspend();
        ImGui::SetNextWindowPos(m_activeBodyParamPopup.anchorPos, ImGuiCond_Appearing);
        ImGui::OpenPopup("##body_param_popup");
        ed::Resume();
    }
    drawDeferredBodyParamPopup();

    if (canvasHoverAllowed && !deferredTooltip.empty()) {
        ed::Suspend();

        ImGui::SetNextWindowPos(ImGui::GetMousePos() + ImVec2(15, 15));
        if (SettingsManager::instance().getSettings().themeName == "Dark") {
            ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(0.1f, 0.1f, 0.1f, 0.95f));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        } else {
            ImGui::PushStyleColor(ImGuiCol_PopupBg, ImVec4(1.0f, 1.0f, 1.0f, 0.95f));
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.0f, 0.0f, 0.0f, 1.0f));
        }
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 4.0f);

        ImGui::BeginTooltip();
        ImGui::TextUnformatted(deferredTooltip.c_str());
        ImGui::EndTooltip();

        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar();

        ed::Resume();
    }
}

void FactoryNodeEditor::ensureConnectionStaggerFresh() const {
    ensureCanvasViewFresh();
    const uint64_t topoGen = m_graph ? m_graph->getTopologyGen() : 0;
    if (!m_staggerDirty &&
        m_staggerCacheTopologyGen == topoGen &&
        m_staggerCacheActiveSubgraphId == m_activeSubgraphId) {
        return;
    }

    m_cachedConnectionStagger.clear();
    m_cachedVisualLinkStagger.clear();
    if (!m_graph) {
        m_staggerCacheTopologyGen = topoGen;
        m_staggerCacheActiveSubgraphId = m_activeSubgraphId;
        m_staggerDirty = false;
        return;
    }

    const auto& directConnIds = m_cachedCanvasView.direct_connection_ids;
    const auto& visualLinks = m_cachedCanvasView.visual_links;
    if (directConnIds.empty() && visualLinks.empty()) {
        m_staggerCacheTopologyGen = topoGen;
        m_staggerCacheActiveSubgraphId = m_activeSubgraphId;
        m_staggerDirty = false;
        return;
    }

    auto portOrderInNode = [&](const Node* node, uint64_t portId, bool isInput) -> size_t {
        if (!node) return 0;
        const auto& list = isInput ? node->input_ports : node->output_ports;
        for (size_t i = 0; i < list.size(); ++i) {
            if (list[i] == portId) return i;
        }
        return 0;
    };

    auto proxyOrderInCard = [&](const SubgraphCardView* card, const std::string& resKey, bool isOutput) -> size_t {
        if (!card) return 0;
        const auto& list = isOutput ? card->output_pins : card->input_pins;
        for (size_t i = 0; i < list.size(); ++i) {
            if (list[i].resource_key == resKey) return i;
        }
        return 0;
    };

    std::vector<LinkTopologyEntry> entries;
    std::vector<uint64_t> directOrderIds;
    std::vector<size_t> visualOrderIndices;
    entries.reserve(directConnIds.size() + visualLinks.size());
    directOrderIds.reserve(directConnIds.size());
    visualOrderIndices.reserve(visualLinks.size());

    for (uint64_t connId : directConnIds) {
        const Connection* c = m_graph->getConnection(connId);
        if (!c) continue;
        const Port* fp = m_graph->getPort(c->from_port);
        const Port* tp = m_graph->getPort(c->to_port);
        const Node* fn = fp ? m_graph->getNode(fp->node_id) : nullptr;
        const Node* tn = tp ? m_graph->getNode(tp->node_id) : nullptr;
        LinkTopologyEntry e;
        e.connectionId = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(IdUtils::toLinkId(c->id).AsPointer()));
        e.fromPortId = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(IdUtils::toPinId(c->from_port).AsPointer()));
        e.toPortId = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(IdUtils::toPinId(c->to_port).AsPointer()));
        e.fromNodeId = fn ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(IdUtils::toNodeId(fn->id).AsPointer())) : 0;
        e.toNodeId = tn ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(IdUtils::toNodeId(tn->id).AsPointer())) : 0;
        e.fromNodeY = fn ? fn->position.y : 0.0f;
        e.toNodeY = tn ? tn->position.y : 0.0f;
        e.fromPortOrder = portOrderInNode(fn, c->from_port, false);
        e.toPortOrder = portOrderInNode(tn, c->to_port, true);
        entries.push_back(e);
        directOrderIds.push_back(c->id);
    }

    auto fillVisualEndpoint = [&](const VisualEndpointKey& ep,
                                  uint64_t& outPortId,
                                  uint64_t& outNodeId,
                                  float& outNodeY,
                                  size_t& outPortOrder) {
        const ed::PinId edPin = resolveVisualEndpointPinId(ep);
        outPortId = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(edPin.AsPointer()));
        switch (ep.kind) {
            case VisualEndpointKind::RealPort: {
                const Port* p = m_graph->getPort(ep.id);
                const Node* n = p ? m_graph->getNode(p->node_id) : nullptr;
                outNodeId = n ? static_cast<uint64_t>(reinterpret_cast<uintptr_t>(IdUtils::toNodeId(n->id).AsPointer())) : 0;
                outNodeY = n ? n->position.y : 0.0f;
                outPortOrder = portOrderInNode(n, ep.id, !ep.is_output);
                break;
            }
            case VisualEndpointKind::SubgraphProxyPin: {
                const Subgraph* sg = m_graph->getSubgraph(ep.id);
                const SubgraphCardView* card = findCachedSubgraphCardView(ep.id);
                outNodeId = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(IdUtils::toSubgraphNodeId(ep.id).AsPointer()));
                outNodeY = sg ? sg->position.y : 0.0f;
                outPortOrder = proxyOrderInCard(card, ep.resource_key, ep.is_output);
                break;
            }
            case VisualEndpointKind::BoundaryPortal: {
                const BoundaryPortalView* portal = findCachedPortalView(ep.id);
                outNodeId = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(IdUtils::toPortalNodeId(ep.id).AsPointer()));
                outNodeY = portal ? portal->position.y : 0.0f;
                outPortOrder = 0;
                break;
            }
        }
    };

    for (size_t i = 0; i < visualLinks.size(); ++i) {
        const auto& vl = visualLinks[i];
        const uint64_t internId = m_subgraphHandles.internVisualLink(vl.key);
        LinkTopologyEntry e;
        e.connectionId = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(IdUtils::toVisualLinkId(internId).AsPointer()));
        fillVisualEndpoint(vl.key.from, e.fromPortId, e.fromNodeId, e.fromNodeY, e.fromPortOrder);
        fillVisualEndpoint(vl.key.to, e.toPortId, e.toNodeId, e.toNodeY, e.toPortOrder);
        entries.push_back(e);
        visualOrderIndices.push_back(i);
    }

    const std::vector<size_t> indices = wire_geom::computeLinkStaggerIndices(entries);
    m_cachedConnectionStagger.reserve(directOrderIds.size());
    for (size_t i = 0; i < directOrderIds.size(); ++i) {
        m_cachedConnectionStagger[directOrderIds[i]] = indices[i];
    }
    m_cachedVisualLinkStagger.reserve(visualOrderIndices.size());
    for (size_t j = 0; j < visualOrderIndices.size(); ++j) {
        m_cachedVisualLinkStagger[visualLinks[visualOrderIndices[j]].key] = indices[directOrderIds.size() + j];
    }

    m_staggerCacheTopologyGen = topoGen;
    m_staggerCacheActiveSubgraphId = m_activeSubgraphId;
    m_staggerDirty = false;
}

void FactoryNodeEditor::ensureConnectionBoundsFresh() const {
    if (!m_graph) {
        m_cachedConnectionBounds.clear();
        m_cachedVisualLinkBounds.clear();
        m_connectionBoundsDirty = false;
        return;
    }

    ensureCanvasViewFresh();
    const uint64_t geomGen = m_graph->getGeometryGen();
    const uint64_t topoGen = m_graph->getTopologyGen();
    const NodeDensity density = SettingsManager::instance().getSettings().nodeDensity;
    if (!m_connectionBoundsDirty &&
        m_connectionBoundsGeometryGen == geomGen &&
        m_connectionBoundsTopologyGen == topoGen &&
        m_connectionBoundsActiveSubgraphId == m_activeSubgraphId &&
        m_connectionBoundsDensity == density) {
        return;
    }

    m_cachedConnectionBounds.clear();
    m_cachedConnectionBounds.reserve(m_cachedCanvasView.direct_connection_ids.size());
    for (uint64_t connId : m_cachedCanvasView.direct_connection_ids) {
        const Connection* conn = m_graph->getConnection(connId);
        if (!conn) continue;
        const Port* fp = m_graph->getPort(conn->from_port);
        const Port* tp = m_graph->getPort(conn->to_port);
        if (!fp || !tp) continue;
        const Node* nodeA = m_graph->getNode(fp->node_id);
        const Node* nodeB = m_graph->getNode(tp->node_id);
        if (!nodeA || !nodeB) continue;
        if (!nodeA->position.isFinite() || !nodeB->position.isFinite()) continue;

        const ImVec2 sizeA = resolveNodeSizeForBounds(*nodeA, *m_graph);
        const ImVec2 sizeB = resolveNodeSizeForBounds(*nodeB, *m_graph);
        const Rect fromPinEdge(
            nodeA->position.x + sizeA.x, nodeA->position.y,
            nodeA->position.x + sizeA.x, nodeA->position.y + sizeA.y);
        const Rect toPinEdge(
            nodeB->position.x, nodeB->position.y,
            nodeB->position.x, nodeB->position.y + sizeB.y);
        const Rect bounds = wire_geom::computeConnectionAABB(
            fromPinEdge, toPinEdge, conn->waypoints, wire_geom::kDefaultLinkCullPadding);

        m_cachedConnectionBounds.push_back(CachedConnectionBounds{
            conn->id, nodeA->id, nodeB->id, bounds
        });
    }

    m_cachedVisualLinkBounds.clear();
    m_cachedVisualLinkBounds.reserve(m_cachedCanvasView.visual_links.size());
    const std::vector<Vec2> kEmptyWaypoints;
    for (size_t i = 0; i < m_cachedCanvasView.visual_links.size(); ++i) {
        const auto& vl = m_cachedCanvasView.visual_links[i];
        const auto fromEdge = resolveVisualEndpointPinEdge(vl.key.from, density);
        const auto toEdge = resolveVisualEndpointPinEdge(vl.key.to, density);
        if (!fromEdge.has_value() || !toEdge.has_value()) continue;

        const CrossingWaypointData* wpData = m_graph->getCrossingWaypoints(vl.key);
        const Rect bounds = wire_geom::computeConnectionAABB(
            *fromEdge, *toEdge,
            wpData ? wpData->waypoints : kEmptyWaypoints,
            wire_geom::kDefaultLinkCullPadding);

        m_cachedVisualLinkBounds.push_back(CachedVisualLinkBounds{i, vl.key, bounds});
    }

    m_connectionBoundsGeometryGen = geomGen;
    m_connectionBoundsTopologyGen = topoGen;
    m_connectionBoundsActiveSubgraphId = m_activeSubgraphId;
    m_connectionBoundsDensity = density;
    m_connectionBoundsDirty = false;
    ++m_connectionBoundsRebuildCount;
}

void FactoryNodeEditor::drawConnections() {
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    auto& edStyle = ed::GetStyle();
    const float canvasInvZoom = ed::GetCurrentZoom();
    const float canvasViewScale = (std::isfinite(canvasInvZoom) && canvasInvZoom > 1e-6f)
        ? (1.0f / canvasInvZoom)
        : 1.0f;
    const bool showLinkLabels = (canvasViewScale >= edStyle.LinkLabelMinZoom);
    if (showLinkLabels) {
        ensureConnectionStaggerFresh();
        edStyle.LinkLabelFont = FontRegistry::resolveMathFont();
        edStyle.LinkLabelFontSize = std::max(10.0f, ImGui::GetFontSize() * 0.80f);
    }

    std::vector<ImVec2> wpBuf;
    int submittedConnections = 0;
    for (uint64_t connId : m_visibleConnectionIds) {
        const Connection* connPtr = m_graph->getConnection(connId);
        if (!connPtr) continue;
        const Connection& c = *connPtr;

        ImVec4 color = pal.isDark ? ImVec4(0.85f, 0.85f, 0.88f, 0.92f) : ImVec4(0.18f, 0.20f, 0.24f, 0.92f);
        float labelAlpha = 1.0f;
        const ImVec4* labelBorderOverride = nullptr;
        if (c.state == WireState::INVALID) {
            color = pal.statusError;
            labelBorderOverride = &pal.statusError;
        } else if (c.state == WireState::INACTIVE) {
            color.w = 0.40f;
            labelAlpha = 0.45f;
        }

        wpBuf.clear();
        if (!c.waypoints.empty()) {
            wpBuf.reserve(c.waypoints.size());
            for (const Vec2& wp : c.waypoints) {
                wpBuf.emplace_back(wp.x, wp.y);
            }
        }

        const ed::LinkId linkId = IdUtils::toLinkId(c.id);
        if (ed::Link(linkId, IdUtils::toPinId(c.from_port), IdUtils::toPinId(c.to_port), color, 1.5f, wpBuf)) {
            ++submittedConnections;
            if (showLinkLabels) {
                const std::string pillText = formatLinkPillText(c);
                auto stIt = m_cachedConnectionStagger.find(c.id);
                const int staggerIdx = (stIt != m_cachedConnectionStagger.end())
                    ? static_cast<int>(stIt->second)
                    : 0;
                const int labelWpIdx = (c.label_waypoint_index.has_value() &&
                                        *c.label_waypoint_index < c.waypoints.size())
                    ? static_cast<int>(*c.label_waypoint_index)
                    : -1;
                ed::SetLinkLabel(linkId, pillText.c_str(), staggerIdx, labelAlpha, labelBorderOverride, labelWpIdx);
            }
            if (m_pendingSelectWaypoint.has_value() && m_pendingSelectWaypoint->first == linkId) {
                ed::SelectLink(linkId, /*append=*/false);
                ed::SelectWaypoint(linkId, m_pendingSelectWaypoint->second);
                m_pendingSelectWaypoint.reset();
            }
        }
    }

    // Submit visible crossing / bundled visual links on active canvas (Subgraphs spec §3.2, §S3, §S6)
    for (size_t vlIdx : m_visibleVisualLinkIndices) {
        if (vlIdx >= m_cachedCanvasView.visual_links.size()) continue;
        const VisualLinkView& vl = m_cachedCanvasView.visual_links[vlIdx];
        const ed::PinId fromPin = resolveVisualEndpointPinId(vl.key.from);
        const ed::PinId toPin = resolveVisualEndpointPinId(vl.key.to);
        if (fromPin == ed::PinId::Invalid || toPin == ed::PinId::Invalid) continue;

        ImVec4 color = pal.isDark ? ImVec4(0.85f, 0.85f, 0.88f, 0.92f) : ImVec4(0.18f, 0.20f, 0.24f, 0.92f);
        float labelAlpha = 1.0f;
        const ImVec4* labelBorderOverride = nullptr;
        if (vl.aggregate_state == WireState::INVALID) {
            color = pal.statusError;
            labelBorderOverride = &pal.statusError;
        } else if (vl.aggregate_state == WireState::INACTIVE) {
            color.w = 0.40f;
            labelAlpha = 0.45f;
        }

        const CrossingWaypointData* wpData = m_graph->getCrossingWaypoints(vl.key);
        wpBuf.clear();
        if (wpData && !wpData->waypoints.empty()) {
            wpBuf.reserve(wpData->waypoints.size());
            for (const Vec2& wp : wpData->waypoints) {
                wpBuf.emplace_back(wp.x, wp.y);
            }
        }

        const uint64_t internId = m_subgraphHandles.internVisualLink(vl.key);
        const ed::LinkId visualLinkId = IdUtils::toVisualLinkId(internId);
        const float thickness = vl.is_bundled() ? 2.4f : 1.5f;
        if (ed::Link(visualLinkId, fromPin, toPin, color, thickness, wpBuf)) {
            ++submittedConnections;
            if (showLinkLabels) {
                const std::string pillText = formatVisualLinkPillText(vl);
                auto stIt = m_cachedVisualLinkStagger.find(vl.key);
                const int staggerIdx = (stIt != m_cachedVisualLinkStagger.end())
                    ? static_cast<int>(stIt->second)
                    : 0;
                const int labelWpIdx = (wpData && wpData->label_waypoint_index.has_value() &&
                                        *wpData->label_waypoint_index < wpData->waypoints.size())
                    ? static_cast<int>(*wpData->label_waypoint_index)
                    : -1;
                ed::SetLinkLabel(visualLinkId, pillText.c_str(), staggerIdx, labelAlpha, labelBorderOverride, labelWpIdx);
            }
            if (m_pendingSelectWaypoint.has_value() && m_pendingSelectWaypoint->first == visualLinkId) {
                ed::SelectLink(visualLinkId, /*append=*/false);
                ed::SelectWaypoint(visualLinkId, m_pendingSelectWaypoint->second);
                m_pendingSelectWaypoint.reset();
            }
        }
    }
    m_debugInfo.visibleConnections = submittedConnections;
    m_pendingSelectWaypoint.reset();
}


#define IMGUI_DEFINE_MATH_OPERATORS
#include "FactoryNodeEditor.h"
#include "FactoryNodeEditorInternal.h"
#include "imgui.h"
#include "imgui_internal.h"
#include "imgui_node_editor.h"
#include "imgui_node_editor_internal.h"

#include <unordered_map>
#include <string>
#include <utility>
#include <cinttypes>
#include <cmath>
#include <cfloat>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <functional>
#include <limits>
#include <unordered_set>

#include "common/IdUtils.h"
#include "common/CopyBuffer.h"
#include "common/FilesystemUtils.h"
#include "common/NumberFormat.h"
#include "common/StringUtils.h"
#include "core/graph/NodeLayout.h"
#include "editor/Theme.h"
#include "editor/widgets/VectorIcons.h"
#include "services/FontRegistry.h"
#include "services/IconCache.h"
#include "services/NotificationManager.h"
#include "services/ProjectIo.h"
#include "services/SettingsManager.h"

namespace ed = ax::NodeEditor;
using namespace factory_editor_internal;

void FactoryNodeEditor::syncActiveCameraToState() {
    if (!m_context || !m_graph) return;
    if (m_pendingAutoFitOnEntry && m_activeSubgraphId != kRootSubgraphId) {
        return;
    }
    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(m_context);
    ImVec2 scroll(0.0f, 0.0f);
    float zoom = 1.0f;
    ed::GetViewState(&scroll, &zoom);
    ed::SetCurrentEditor(prevCtx);

    if (!std::isfinite(scroll.x) || !std::isfinite(scroll.y)) {
        scroll = ImVec2(0.0f, 0.0f);
    }
    if (!std::isfinite(zoom) || zoom <= 0.0f) {
        zoom = 1.0f;
    }

    const SubgraphCamera cam{Vec2{scroll.x, scroll.y}, zoom, /*initialized=*/true};
    if (m_activeSubgraphId == kRootSubgraphId) {
        m_rootCamera = cam;
    } else if (m_graph->getSubgraph(m_activeSubgraphId) != nullptr) {
        m_graph->setSubgraphCamera(m_activeSubgraphId, cam);
    }
}

void FactoryNodeEditor::refreshAncestorFallbackChain() {
    if (!m_graph) {
        m_activeSubgraphAncestorFallback = {kRootSubgraphId};
        return;
    }
    if (m_activeSubgraphId == kRootSubgraphId || m_graph->getSubgraph(m_activeSubgraphId) != nullptr) {
        m_activeSubgraphAncestorFallback = m_graph->getSubgraphPath(m_activeSubgraphId);
        if (m_activeSubgraphAncestorFallback.empty()) {
            m_activeSubgraphAncestorFallback = {kRootSubgraphId};
        }
    }
}

bool FactoryNodeEditor::enterSubgraph(uint64_t targetSubgraphId, bool recordHistory) {
    if (!m_graph) return false;
    if (targetSubgraphId != kRootSubgraphId && m_graph->getSubgraph(targetSubgraphId) == nullptr) {
        return false;
    }
    if (m_activeSubgraphId == targetSubgraphId) {
        return true;
    }
    if (m_inEditorBeginEnd) {
        m_pendingNav = PendingNavRequest{PendingNavRequest::Kind::EnterSubgraph, targetSubgraphId, recordHistory};
        return true;
    }
    return enterSubgraphImmediate(targetSubgraphId, recordHistory);
}

bool FactoryNodeEditor::enterSubgraphImmediate(uint64_t targetSubgraphId, bool recordHistory) {
    if (!m_graph) return false;
    if (targetSubgraphId != kRootSubgraphId && m_graph->getSubgraph(targetSubgraphId) == nullptr) {
        return false;
    }
    if (m_activeSubgraphId == targetSubgraphId) {
        return true;
    }

    // 1. Commit any active inline math / param / constraint edits before switching scope (§7.2)
    commitPendingEdits();

    // 2. Save outgoing canvas camera (skip if outgoing subgraph was already deleted or never auto-fitted)
    if (m_context) {
        const bool outgoingExists =
            (m_activeSubgraphId == kRootSubgraphId) || (m_graph->getSubgraph(m_activeSubgraphId) != nullptr);
        if (outgoingExists && !m_pendingAutoFitOnEntry) {
            syncActiveCameraToState();
        }
    }

    // 3. Switch active scope & update ancestor fallback chain + navigation history
    m_activeSubgraphId = targetSubgraphId;
    m_graph->setActiveSubgraphId(targetSubgraphId);
    refreshAncestorFallbackChain();
    if (recordHistory) {
        m_navHistory.push(targetSubgraphId);
    }

    // 4. Clear editor selection, transient interactions, popups, and library state (§7.2 step 7)
    m_selectedNodeIds.clear();
    m_selectedSubgraphIds.clear();
    m_selectedPortalIds.clear();
    m_selectedLinkIds.clear();
    m_selectedVisualLinkIds.clear();
    ++m_selectionGen;

    m_liveCreatedWaypoint.reset();
    m_liveCrossingWaypointDrag.reset();
    m_pendingSelectWaypoint.reset();
    m_dragInitialWaypoints.clear();
    m_dragInitialCrossingWaypoints.clear();
    m_dragInitialPortalSavedPositions.clear();
    m_dragInitialPortalEffectivePositions.clear();
    m_nodeDragTrackingActive = false;
    m_openPinContextMenuDeferred = false;
    m_openMachineConstraintPopover = false;
    m_portChooser.shouldOpen = false;
    m_portChooser.open = false;
    m_openProxyPinPopoverDeferred = false;
    m_proxyPinPopoverOpen = false;
    m_proxyPinMathSessions.clear();
    m_proxyPinEditBuffers.clear();
    m_subgraphBoundaryPortMathSessions.clear();
    m_openRenameSubgraphPopupDeferred = false;
    m_renameSubgraphPopupOpen = false;
    m_contextPinProxyOrigin.reset();
    m_recipePickerProxyContext.reset();
    m_recipePickerOpen = false;
    m_rightClickMachineCountNodeId = static_cast<uint64_t>(-1);
    m_pendingMachineContextMenuNodeId = static_cast<uint64_t>(-1);
    m_activeBodyParamPopup = PendingParamPopup{};
    m_pendingBodyParamPopup = PendingParamPopup{};
    m_showFitViewConfirmation = false;
    m_flowAnimationUntil = 0.0;
    m_navigationAnimationUntil = 0.0;

    if (m_context) {
        ed::EditorContext* prevCtx = ed::GetCurrentEditor();
        ed::SetCurrentEditor(m_context);
        ed::ClearSelection();
        ed::ResetTransientState();
        ed::SetCurrentEditor(prevCtx);
    }

    // 5. Invalidate canvas projection, spatial index, link bounds, and scoped totals caches (§7.2 step 8)
    m_canvasViewValid = false;
    m_quadtreeNeedsRebuild = true;
    m_staggerDirty = true;
    m_connectionBoundsDirty = true;
    ++m_scopeGen;

    // 6. Restore target camera or defer first-entry auto-fit (§7.2 step 9)
    if (m_context) {
        SubgraphCamera targetCam;
        if (targetSubgraphId == kRootSubgraphId) {
            targetCam = m_rootCamera;
        } else if (const Subgraph* targetSg = m_graph->getSubgraph(targetSubgraphId)) {
            targetCam = targetSg->camera;
        }

        ed::EditorContext* prevCtx = ed::GetCurrentEditor();
        ed::SetCurrentEditor(m_context);
        if (targetCam.initialized) {
            const ImVec2 sc(targetCam.scroll.isFinite() ? targetCam.scroll.x : 0.0f,
                            targetCam.scroll.isFinite() ? targetCam.scroll.y : 0.0f);
            const float zm = (std::isfinite(targetCam.zoom) && targetCam.zoom > 0.0f)
                ? targetCam.zoom : 1.0f;
            ed::SetViewState(sc, zm);
            m_lastZoom = zm;
            m_pendingAutoFitOnEntry = false;
        } else {
            ImVec2 baseScroll(0.0f, 0.0f);
            float baseZoom = 1.0f;
            ed::GetViewState(&baseScroll, &baseZoom);
            m_pendingAutoFitBaselineScroll = Vec2{baseScroll.x, baseScroll.y};
            m_pendingAutoFitBaselineZoom = baseZoom;
            m_pendingAutoFitOnEntry = true;
        }
        ed::SetCurrentEditor(prevCtx);
    }

    return true;
}

bool FactoryNodeEditor::setActiveSubgraphId(uint64_t subgraphId) {
    return enterSubgraph(subgraphId, /*recordHistory=*/true);
}

bool FactoryNodeEditor::stepOutToParent() {
    if (!m_graph || m_activeSubgraphId == kRootSubgraphId) {
        return false;
    }
    const Subgraph* cur = m_graph->getSubgraph(m_activeSubgraphId);
    const uint64_t parentId = cur ? cur->parent_id : kRootSubgraphId;
    return enterSubgraph(parentId, /*recordHistory=*/true);
}

bool FactoryNodeEditor::stepInHoveredOrSelected(bool allowHovered, bool allowSelected) {
    if (!m_graph || !m_context) return false;
    ensureCanvasViewFresh();

    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(m_context);
    const ed::NodeId hoveredNode = allowHovered ? ed::GetHoveredNode() : ed::NodeId::Invalid;
    ed::SetCurrentEditor(prevCtx);

    if (allowHovered && hoveredNode != ed::NodeId::Invalid) {
        const auto kind = IdUtils::classifyNodeId(hoveredNode);
        if (kind == IdUtils::NodeIdKind::SubgraphCard) {
            return enterSubgraph(IdUtils::fromSubgraphNodeId(hoveredNode), /*recordHistory=*/true);
        }
        if (kind == IdUtils::NodeIdKind::BoundaryPortal) {
            const uint64_t peerPortId = IdUtils::fromPortalNodeId(hoveredNode);
            if (const BoundaryPortalView* portal = findCachedPortalView(peerPortId)) {
                focusNode(portal->peer_node_id, /*zoomToFit=*/false);
                return true;
            }
        }
    }

    if (allowSelected) {
        syncSelectionCache();
        if (m_selectedSubgraphIds.size() == 1 && m_selectedNodeIds.empty() && m_selectedPortalIds.empty()) {
            return enterSubgraph(m_selectedSubgraphIds[0], /*recordHistory=*/true);
        }
        if (m_selectedPortalIds.size() == 1 && m_selectedNodeIds.empty() && m_selectedSubgraphIds.empty()) {
            if (const BoundaryPortalView* portal = findCachedPortalView(m_selectedPortalIds[0])) {
                focusNode(portal->peer_node_id, /*zoomToFit=*/false);
                return true;
            }
        }
    }

    return false;
}

bool FactoryNodeEditor::canNavigateBack() const {
    if (!m_graph || m_navHistory.entries.empty() ||
        m_navHistory.cursor == 0 || m_navHistory.cursor >= m_navHistory.entries.size()) {
        return false;
    }
    for (size_t i = m_navHistory.cursor; i-- > 0;) {
        const uint64_t candidate = m_navHistory.entries[i];
        const bool exists = (candidate == kRootSubgraphId || m_graph->getSubgraph(candidate) != nullptr);
        if (exists && candidate != m_activeSubgraphId) {
            return true;
        }
    }
    return false;
}

bool FactoryNodeEditor::canNavigateForward() const {
    if (!m_graph || m_navHistory.entries.empty() ||
        m_navHistory.cursor + 1 >= m_navHistory.entries.size()) {
        return false;
    }
    for (size_t i = m_navHistory.cursor + 1; i < m_navHistory.entries.size(); ++i) {
        const uint64_t candidate = m_navHistory.entries[i];
        const bool exists = (candidate == kRootSubgraphId || m_graph->getSubgraph(candidate) != nullptr);
        if (exists && candidate != m_activeSubgraphId) {
            return true;
        }
    }
    return false;
}

bool FactoryNodeEditor::navigateBack() {
    if (!m_graph) return false;
    while (auto target = m_navHistory.goBack(*m_graph)) {
        if (*target != m_activeSubgraphId) {
            return enterSubgraph(*target, /*recordHistory=*/false);
        }
    }
    return false;
}

bool FactoryNodeEditor::navigateForward() {
    if (!m_graph) return false;
    while (auto target = m_navHistory.goForward(*m_graph)) {
        if (*target != m_activeSubgraphId) {
            return enterSubgraph(*target, /*recordHistory=*/false);
        }
    }
    return false;
}

void FactoryNodeEditor::flushPendingNavigation() {
    if (m_pendingNav.kind == PendingNavRequest::Kind::None) {
        return;
    }
    const PendingNavRequest req = m_pendingNav;
    m_pendingNav = PendingNavRequest{};
    switch (req.kind) {
        case PendingNavRequest::Kind::EnterSubgraph:
            enterSubgraphImmediate(req.targetId, req.flag);
            break;
        case PendingNavRequest::Kind::FocusNode:
            focusNodeImmediate(req.targetId, req.flag);
            break;
        case PendingNavRequest::Kind::FocusSubgraph:
            focusSubgraphImmediate(req.targetId, req.flag);
            break;
        case PendingNavRequest::Kind::FocusConnection:
            focusConnectionImmediate(req.targetId);
            break;
        case PendingNavRequest::Kind::None:
            break;
    }
}

void FactoryNodeEditor::applyPendingAutoFitOnEntry() {
    if (!m_pendingAutoFitOnEntry || !m_context || !m_graph || !m_hasRenderedOnce) {
        return;
    }
    m_pendingAutoFitOnEntry = false;

    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(m_context);
    ImVec2 curScroll(0.0f, 0.0f);
    float curZoom = 1.0f;
    ed::GetViewState(&curScroll, &curZoom);

    // If caller explicitly set a custom view state after enterSubgraph(), respect it instead of clobbering.
    const bool externallyOverridden =
        (std::abs(curScroll.x - m_pendingAutoFitBaselineScroll.x) > 1e-3f) ||
        (std::abs(curScroll.y - m_pendingAutoFitBaselineScroll.y) > 1e-3f) ||
        (std::abs(curZoom - m_pendingAutoFitBaselineZoom) > 1e-4f);

    if (!externallyOverridden) {
        fitViewWithDuration(/*force=*/true, /*duration=*/0.0f);
        ed::GetViewState(&curScroll, &curZoom);
    }

    if (!std::isfinite(curScroll.x) || !std::isfinite(curScroll.y)) {
        curScroll = ImVec2(0.0f, 0.0f);
    }
    if (!std::isfinite(curZoom) || curZoom <= 0.0f) {
        curZoom = 1.0f;
    }
    m_lastZoom = curZoom;
    ed::SetCurrentEditor(prevCtx);

    const SubgraphCamera cam{Vec2{curScroll.x, curScroll.y}, curZoom, /*initialized=*/true};
    if (m_activeSubgraphId == kRootSubgraphId) {
        m_rootCamera = cam;
    } else if (m_graph->getSubgraph(m_activeSubgraphId) != nullptr) {
        m_graph->setSubgraphCamera(m_activeSubgraphId, cam);
    }
}

void FactoryNodeEditor::ensureActiveSubgraphValidAfterMutation() {
    if (!m_graph) return;
    if (m_activeSubgraphId != kRootSubgraphId && m_graph->getSubgraph(m_activeSubgraphId) == nullptr) {
        const uint64_t surviving = resolveSurvivingSubgraphAncestor(*m_graph, m_activeSubgraphAncestorFallback);
        // Silent in-place fallback to nearest surviving ancestor (§6.5, S14)
        enterSubgraph(surviving, /*recordHistory=*/false);
    } else {
        refreshAncestorFallbackChain();
    }
}


void FactoryNodeEditor::selectAll() {
    ensureCanvasViewFresh();
    ed::ClearSelection();
    for (uint64_t nid : m_cachedCanvasView.direct_node_ids) {
        ed::SelectNode(IdUtils::toNodeId(nid), true);
    }
    for (const auto& card : m_cachedCanvasView.subgraph_cards) {
        ed::SelectNode(IdUtils::toSubgraphNodeId(card.subgraph_id), true);
    }
    for (const auto& portal : m_cachedCanvasView.portals) {
        ed::SelectNode(IdUtils::toPortalNodeId(portal.peer_port_id), true);
    }
    syncSelectionCache();
    VLOG(1) << "Selected all items on active canvas. At " << m_editorName;
}


void FactoryNodeEditor::selectCanvasItems(
    const std::vector<uint64_t>& nodeIds,
    const std::vector<uint64_t>& subgraphIds,
    bool append) {
    if (!m_context || !m_graph) return;
    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(m_context);
    if (!append) {
        ed::ClearSelection();
    }
    for (uint64_t nid : nodeIds) {
        if (const Node* n = m_graph->getNode(nid); n && n->subgraph_id == m_activeSubgraphId) {
            ed::SelectNode(IdUtils::toNodeId(nid), /*append=*/true);
        }
    }
    for (uint64_t sgId : subgraphIds) {
        if (const Subgraph* sg = m_graph->getSubgraph(sgId); sg && sg->parent_id == m_activeSubgraphId) {
            ed::SelectNode(IdUtils::toSubgraphNodeId(sgId), /*append=*/true);
        }
    }
    syncSelectionCache();
    ed::SetCurrentEditor(prevCtx);
}

void FactoryNodeEditor::showFlow() {
    ed::SetCurrentEditor(m_context);
    m_flowAnimationUntil = glfwGetTime() + static_cast<double>(ed::GetStyle().FlowDuration);
    for (uint64_t connId : m_visibleConnectionIds) {
        ed::Flow(IdUtils::toLinkId(connId)); // Show flow only for viewport-visible connections (REV-8)
    }
    for (size_t vlIdx : m_visibleVisualLinkIndices) {
        if (vlIdx >= m_cachedCanvasView.visual_links.size()) continue;
        const uint64_t internId = m_subgraphHandles.internVisualLink(
            m_cachedCanvasView.visual_links[vlIdx].key);
        ed::Flow(IdUtils::toVisualLinkId(internId));
    }
}

void FactoryNodeEditor::fitView(bool force) {
    fitViewWithDuration(force, -1.0f);
}

void FactoryNodeEditor::fitViewWithDuration(bool force, float duration) {
    ensureCanvasViewFresh();
    const size_t totalCanvasItems =
        m_cachedCanvasView.direct_node_ids.size() +
        m_cachedCanvasView.subgraph_cards.size() +
        m_cachedCanvasView.portals.size();

    if (!force && totalCanvasItems > 1000) {
        m_showFitViewConfirmation = true;
        return;
    }

    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(m_context);
    if (duration != 0.0f) {
        m_navigationAnimationUntil = glfwGetTime() + static_cast<double>(ed::GetStyle().ScrollDuration);
    }

    if (totalCanvasItems > 0) {
        const NodeDensity density = SettingsManager::instance().getSettings().nodeDensity;
        ImRect contentBounds;
        bool isFirst = true;
        auto addBounds = [&](const ImVec2& pos, const ImVec2& sz) {
            if (!std::isfinite(pos.x) || !std::isfinite(pos.y) ||
                std::abs(pos.x) >= kMaxCanvasCoord || std::abs(pos.y) >= kMaxCanvasCoord) {
                return;
            }
            const ImRect rect(pos, pos + sz);
            if (isFirst) {
                contentBounds = rect;
                isFirst = false;
            } else {
                contentBounds.Add(rect);
            }
        };

        for (uint64_t nid : m_cachedCanvasView.direct_node_ids) {
            const Node* node = m_graph->getNode(nid);
            if (!node) continue;
            addBounds(ImVec2(node->position.x, node->position.y), resolveNodeSizeForBounds(*node, *m_graph));
        }
        for (const auto& card : m_cachedCanvasView.subgraph_cards) {
            const Subgraph* sg = m_graph->getSubgraph(card.subgraph_id);
            if (!sg) continue;
            const NodeLayout layout = computeSubgraphCardLayout(card, density);
            addBounds(ImVec2(sg->position.x, sg->position.y), ImVec2(layout.size.x, layout.size.y));
        }
        for (const auto& portal : m_cachedCanvasView.portals) {
            const NodeLayout layout = computePortalCardLayout(portal, density);
            addBounds(ImVec2(portal.position.x, portal.position.y), ImVec2(layout.size.x, layout.size.y));
        }

        if (!isFirst) {
            // Add some padding so items aren't right at the edge of the view
            const float padding = 100.0f;
            contentBounds.Min.x -= padding;
            contentBounds.Min.y -= padding;
            contentBounds.Max.x += padding;
            contentBounds.Max.y += padding;

            ed::NavigateTo(contentBounds, /*zoomIn=*/true, duration);
            if (duration == 0.0f) {
                ImVec2 sc(0.0f, 0.0f);
                float zm = 1.0f;
                ed::GetViewState(&sc, &zm);
                ed::SetViewState(sc, zm);
                if (std::isfinite(zm) && zm > 0.0f) {
                    m_lastZoom = zm;
                }
            }
        }
    } else {
        if (duration == 0.0f) {
            ed::SetViewState(ImVec2(0.0f, 0.0f), 1.0f);
            m_lastZoom = 1.0f;
        } else {
            ed::NavigateToContent(duration);
        }
    }
    ed::SetCurrentEditor(prevCtx);
}

void FactoryNodeEditor::fitSelection() {
    if (!m_context || !m_graph) return;
    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(m_context);
    syncSelectionCache();
    ensureCanvasViewFresh();

    if (m_selectedNodeIds.empty() && m_selectedSubgraphIds.empty() && m_selectedPortalIds.empty()) {
        ed::SetCurrentEditor(prevCtx);
        fitView();
        return;
    }

    const NodeDensity density = SettingsManager::instance().getSettings().nodeDensity;
    ImRect bounds;
    bool first = true;
    auto addRect = [&](const ImVec2& pos, const ImVec2& sz) {
        if (!std::isfinite(pos.x) || !std::isfinite(pos.y) ||
            std::abs(pos.x) >= kMaxCanvasCoord || std::abs(pos.y) >= kMaxCanvasCoord) {
            return;
        }
        const ImRect r(pos, pos + sz);
        if (first) {
            bounds = r;
            first = false;
        } else {
            bounds.Add(r);
        }
    };

    for (uint64_t nid : m_selectedNodeIds) {
        const Node* node = m_graph->getNode(nid);
        if (!node) continue;
        addRect(ImVec2(node->position.x, node->position.y), resolveNodeSizeForBounds(*node, *m_graph));
    }
    for (uint64_t sgId : m_selectedSubgraphIds) {
        const Subgraph* sg = m_graph->getSubgraph(sgId);
        const SubgraphCardView* card = findCachedSubgraphCardView(sgId);
        if (!sg || !card) continue;
        const NodeLayout layout = computeSubgraphCardLayout(*card, density);
        addRect(ImVec2(sg->position.x, sg->position.y), ImVec2(layout.size.x, layout.size.y));
    }
    for (uint64_t peerPortId : m_selectedPortalIds) {
        const BoundaryPortalView* portal = findCachedPortalView(peerPortId);
        if (!portal) continue;
        const NodeLayout layout = computePortalCardLayout(*portal, density);
        addRect(ImVec2(portal->position.x, portal->position.y), ImVec2(layout.size.x, layout.size.y));
    }

    if (!first) {
        constexpr float kPadding = 100.0f;
        bounds.Expand(kPadding);
        m_navigationAnimationUntil = glfwGetTime() + static_cast<double>(ed::GetStyle().ScrollDuration);
        ed::NavigateTo(bounds, /*zoomIn=*/true);
    }
    ed::SetCurrentEditor(prevCtx);
}

void FactoryNodeEditor::resetZoom() {
    if (!m_context) return;
    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(m_context);
    ImVec2 scroll(0.0f, 0.0f);
    float zoom = 1.0f;
    ed::GetViewState(&scroll, &zoom);
    if (!std::isfinite(zoom) || zoom <= 0.0f) {
        zoom = 1.0f;
    }
    ImVec2 canvasSize = (m_windowSize.x > 0.0f && m_windowSize.y > 0.0f) ? m_windowSize : ed::GetScreenSize();
    if (!std::isfinite(canvasSize.x) || canvasSize.x <= 0.0f) canvasSize.x = 800.0f;
    if (!std::isfinite(canvasSize.y) || canvasSize.y <= 0.0f) canvasSize.y = 600.0f;

    const ImVec2 center((scroll.x + canvasSize.x * 0.5f) / zoom,
                        (scroll.y + canvasSize.y * 0.5f) / zoom);
    const ImVec2 newScroll(center.x - canvasSize.x * 0.5f,
                           center.y - canvasSize.y * 0.5f);
    ed::SetViewState(newScroll, 1.0f);
    m_lastZoom = 1.0f;
    ed::SetCurrentEditor(prevCtx);
}

void FactoryNodeEditor::focusNode(uint64_t nodeId, bool zoomToFit) {
    if (!m_context || !m_graph || !m_graph->getNode(nodeId)) return;
    if (m_inEditorBeginEnd) {
        m_pendingNav = PendingNavRequest{PendingNavRequest::Kind::FocusNode, nodeId, zoomToFit};
        return;
    }
    focusNodeImmediate(nodeId, zoomToFit);
}

void FactoryNodeEditor::focusNodeImmediate(uint64_t nodeId, bool zoomToFit) {
    if (!m_context || !m_graph) return;
    const Node* node = m_graph->getNode(nodeId);
    if (!node) return;
    const bool switchedScope = (node->subgraph_id != m_activeSubgraphId);
    if (switchedScope) {
        if (!enterSubgraphImmediate(node->subgraph_id, /*recordHistory=*/true)) {
            return;
        }
        node = m_graph->getNode(nodeId);
        if (!node) return;
    }

    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(m_context);
    ed::SelectNode(IdUtils::toNodeId(nodeId), /*append=*/false);
    syncSelectionCache();

    const ImVec2 pos(node->position.x, node->position.y);
    if (std::isfinite(pos.x) && std::isfinite(pos.y) &&
        std::abs(pos.x) < kMaxCanvasCoord && std::abs(pos.y) < kMaxCanvasCoord) {
        const ImVec2 sz = resolveNodeSizeForBounds(*node, *m_graph);
        ImRect bounds(pos, pos + sz);
        if (zoomToFit) {
            bounds.Expand(120.0f);
        }

        // If we just entered an uninitialized subgraph specifically to focus this node, cancel
        // full-subgraph auto-fit and center directly on the target node at 100% zoom (or zoomed to fit).
        if (m_pendingAutoFitOnEntry) {
            m_pendingAutoFitOnEntry = false;
            ImVec2 canvasSize = (m_windowSize.x > 4.0f && m_windowSize.y > 4.0f) ? m_windowSize : ed::GetScreenSize();
            if (!std::isfinite(canvasSize.x) || canvasSize.x <= 4.0f) canvasSize.x = 800.0f;
            if (!std::isfinite(canvasSize.y) || canvasSize.y <= 4.0f) canvasSize.y = 600.0f;
            const ImVec2 center = bounds.GetCenter();
            ed::SetViewState(ImVec2(center.x - canvasSize.x * 0.5f, center.y - canvasSize.y * 0.5f), 1.0f);
            if (zoomToFit && m_hasRenderedOnce) {
                ed::NavigateTo(bounds, /*zoomIn=*/true, /*duration=*/0.0f);
                ImVec2 sc(0.0f, 0.0f);
                float zm = 1.0f;
                ed::GetViewState(&sc, &zm);
                ed::SetViewState(sc, zm);
                if (std::isfinite(zm) && zm > 0.0f) m_lastZoom = zm;
            } else {
                m_lastZoom = 1.0f;
            }
            ed::SetCurrentEditor(prevCtx);
            syncActiveCameraToState();
            return;
        }

        const float navDuration = switchedScope ? 0.0f : -1.0f;
        if (navDuration != 0.0f) {
            m_navigationAnimationUntil = glfwGetTime() + static_cast<double>(ed::GetStyle().ScrollDuration);
        }
        ed::NavigateTo(bounds, zoomToFit, navDuration);
        if (navDuration == 0.0f) {
            ImVec2 sc(0.0f, 0.0f);
            float zm = 1.0f;
            ed::GetViewState(&sc, &zm);
            ed::SetViewState(sc, zm);
            if (std::isfinite(zm) && zm > 0.0f) m_lastZoom = zm;
        }
    }
    ed::SetCurrentEditor(prevCtx);
    if (switchedScope) {
        syncActiveCameraToState();
    }
}

void FactoryNodeEditor::focusSubgraph(uint64_t subgraphId, bool zoomToFit) {
    if (!m_context || !m_graph || !m_graph->getSubgraph(subgraphId)) return;
    if (m_inEditorBeginEnd) {
        m_pendingNav = PendingNavRequest{PendingNavRequest::Kind::FocusSubgraph, subgraphId, zoomToFit};
        return;
    }
    focusSubgraphImmediate(subgraphId, zoomToFit);
}

void FactoryNodeEditor::focusSubgraphImmediate(uint64_t subgraphId, bool zoomToFit) {
    if (!m_context || !m_graph) return;
    const Subgraph* sg = m_graph->getSubgraph(subgraphId);
    if (!sg) return;

    const bool switchedScope = (sg->parent_id != m_activeSubgraphId);
    if (switchedScope) {
        if (!enterSubgraphImmediate(sg->parent_id, /*recordHistory=*/true)) {
            return;
        }
        sg = m_graph->getSubgraph(subgraphId);
        if (!sg) return;
    }

    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(m_context);
    ed::SelectNode(IdUtils::toSubgraphNodeId(subgraphId), /*append=*/false);
    syncSelectionCache();

    ensureCanvasViewFresh();
    const ImVec2 pos(sg->position.x, sg->position.y);
    if (std::isfinite(pos.x) && std::isfinite(pos.y) &&
        std::abs(pos.x) < kMaxCanvasCoord && std::abs(pos.y) < kMaxCanvasCoord) {
        ImVec2 sz(sg->size.x, sg->size.y);
        if (const SubgraphCardView* card = findCachedSubgraphCardView(subgraphId)) {
            const NodeLayout layout = computeSubgraphCardLayout(
                *card, SettingsManager::instance().getSettings().nodeDensity);
            sz = ImVec2(layout.size.x, layout.size.y);
        } else if (sz.x <= 1.0f || sz.y <= 1.0f) {
            sz = ImVec2(220.0f, 100.0f);
        }
        ImRect bounds(pos, pos + sz);
        if (zoomToFit) {
            bounds.Expand(120.0f);
        }

        if (m_pendingAutoFitOnEntry) {
            m_pendingAutoFitOnEntry = false;
            ImVec2 canvasSize = (m_windowSize.x > 4.0f && m_windowSize.y > 4.0f) ? m_windowSize : ed::GetScreenSize();
            if (!std::isfinite(canvasSize.x) || canvasSize.x <= 4.0f) canvasSize.x = 800.0f;
            if (!std::isfinite(canvasSize.y) || canvasSize.y <= 4.0f) canvasSize.y = 600.0f;
            const ImVec2 center = bounds.GetCenter();
            ed::SetViewState(ImVec2(center.x - canvasSize.x * 0.5f, center.y - canvasSize.y * 0.5f), 1.0f);
            if (zoomToFit && m_hasRenderedOnce) {
                ed::NavigateTo(bounds, /*zoomIn=*/true, /*duration=*/0.0f);
                ImVec2 sc(0.0f, 0.0f);
                float zm = 1.0f;
                ed::GetViewState(&sc, &zm);
                ed::SetViewState(sc, zm);
                if (std::isfinite(zm) && zm > 0.0f) m_lastZoom = zm;
            } else {
                m_lastZoom = 1.0f;
            }
            ed::SetCurrentEditor(prevCtx);
            syncActiveCameraToState();
            return;
        }

        const float navDuration = switchedScope ? 0.0f : -1.0f;
        if (navDuration != 0.0f) {
            m_navigationAnimationUntil = glfwGetTime() + static_cast<double>(ed::GetStyle().ScrollDuration);
        }
        ed::NavigateTo(bounds, zoomToFit, navDuration);
        if (navDuration == 0.0f) {
            ImVec2 sc(0.0f, 0.0f);
            float zm = 1.0f;
            ed::GetViewState(&sc, &zm);
            ed::SetViewState(sc, zm);
            if (std::isfinite(zm) && zm > 0.0f) m_lastZoom = zm;
        }
    }
    ed::SetCurrentEditor(prevCtx);
    if (switchedScope) {
        syncActiveCameraToState();
    }
}

void FactoryNodeEditor::focusConnection(uint64_t connId) {
    if (!m_context || !m_graph || !m_graph->getConnection(connId)) return;
    if (m_inEditorBeginEnd) {
        m_pendingNav = PendingNavRequest{PendingNavRequest::Kind::FocusConnection, connId, false};
        return;
    }
    focusConnectionImmediate(connId);
}

void FactoryNodeEditor::focusConnectionImmediate(uint64_t connId) {
    if (!m_context || !m_graph) return;
    const Connection* conn = m_graph->getConnection(connId);
    if (!conn) return;

    const Port* fromPort = m_graph->getPort(conn->from_port);
    const Port* toPort = m_graph->getPort(conn->to_port);
    const Node* fromNode = fromPort ? m_graph->getNode(fromPort->node_id) : nullptr;
    const Node* toNode = toPort ? m_graph->getNode(toPort->node_id) : nullptr;

    const bool isSameSubgraph = (fromNode && toNode && fromNode->subgraph_id == toNode->subgraph_id);
    bool switchedScope = false;

    if (isSameSubgraph) {
        if (fromNode->subgraph_id != m_activeSubgraphId) {
            if (!enterSubgraphImmediate(fromNode->subgraph_id, /*recordHistory=*/true)) {
                return;
            }
            switchedScope = true;
            conn = m_graph->getConnection(connId);
            fromPort = conn ? m_graph->getPort(conn->from_port) : nullptr;
            toPort = conn ? m_graph->getPort(conn->to_port) : nullptr;
            fromNode = fromPort ? m_graph->getNode(fromPort->node_id) : nullptr;
            toNode = toPort ? m_graph->getNode(toPort->node_id) : nullptr;
            if (!conn) return;
        }

        ed::EditorContext* prevCtx = ed::GetCurrentEditor();
        ed::SetCurrentEditor(m_context);
        ed::SelectLink(IdUtils::toLinkId(connId), /*append=*/false);
        syncSelectionCache();

        ImRect bounds;
        bool hasBounds = false;
        auto addNode = [&](const Node* n) {
            if (!n) return;
            const ImVec2 pos(n->position.x, n->position.y);
            if (!std::isfinite(pos.x) || !std::isfinite(pos.y) ||
                std::abs(pos.x) >= kMaxCanvasCoord || std::abs(pos.y) >= kMaxCanvasCoord) {
                return;
            }
            const ImRect r(pos, pos + resolveNodeSizeForBounds(*n, *m_graph));
            if (!hasBounds) {
                bounds = r;
                hasBounds = true;
            } else {
                bounds.Add(r);
            }
        };
        addNode(fromNode);
        addNode(toNode);
        for (const Vec2& wp : conn->waypoints) {
            if (wp.isFinite() && std::abs(wp.x) < kMaxCanvasCoord && std::abs(wp.y) < kMaxCanvasCoord) {
                const ImVec2 p(wp.x, wp.y);
                if (!hasBounds) {
                    bounds = ImRect(p, p);
                    hasBounds = true;
                } else {
                    bounds.Add(p);
                }
            }
        }
        if (hasBounds) {
            bounds.Expand(80.0f);
            if (m_pendingAutoFitOnEntry) {
                m_pendingAutoFitOnEntry = false;
                ImVec2 canvasSize = (m_windowSize.x > 4.0f && m_windowSize.y > 4.0f) ? m_windowSize : ed::GetScreenSize();
                if (!std::isfinite(canvasSize.x) || canvasSize.x <= 4.0f) canvasSize.x = 800.0f;
                if (!std::isfinite(canvasSize.y) || canvasSize.y <= 4.0f) canvasSize.y = 600.0f;
                const ImVec2 center = bounds.GetCenter();
                ed::SetViewState(ImVec2(center.x - canvasSize.x * 0.5f, center.y - canvasSize.y * 0.5f), 1.0f);
                m_lastZoom = 1.0f;
            } else {
                const float navDuration = switchedScope ? 0.0f : -1.0f;
                if (navDuration != 0.0f) {
                    m_navigationAnimationUntil = glfwGetTime() + static_cast<double>(ed::GetStyle().ScrollDuration);
                }
                ed::NavigateTo(bounds, /*zoomIn=*/false, navDuration);
                if (navDuration == 0.0f) {
                    ImVec2 sc(0.0f, 0.0f);
                    float zm = 1.0f;
                    ed::GetViewState(&sc, &zm);
                    ed::SetViewState(sc, zm);
                }
            }
        }
        ed::SetCurrentEditor(prevCtx);
        if (switchedScope) {
            syncActiveCameraToState();
        }
        return;
    }

    // Crossing connection: stay in current canvas if visible here as a VisualLink, else jump to fromNode's subgraph.
    auto findVisualLinkForConn = [&]() -> const VisualLinkView* {
        ensureCanvasViewFresh();
        for (const auto& vl : m_cachedCanvasView.visual_links) {
            if (std::find(vl.connection_ids.begin(), vl.connection_ids.end(), connId) != vl.connection_ids.end()) {
                return &vl;
            }
        }
        return nullptr;
    };

    const VisualLinkView* vl = findVisualLinkForConn();
    if (!vl && fromNode && fromNode->subgraph_id != m_activeSubgraphId) {
        if (enterSubgraphImmediate(fromNode->subgraph_id, /*recordHistory=*/true)) {
            switchedScope = true;
            vl = findVisualLinkForConn();
        }
    }

    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(m_context);
    if (vl) {
        const uint64_t vlHandle = m_subgraphHandles.internVisualLink(vl->key);
        ed::SelectLink(IdUtils::toVisualLinkId(vlHandle), /*append=*/false);
        syncSelectionCache();
        ensureConnectionBoundsFresh();
        ImRect bounds;
        bool hasBounds = false;
        for (const auto& cb : m_cachedVisualLinkBounds) {
            if (cb.key == vl->key) {
                bounds = ImRect(ImVec2(cb.bounds.min.x, cb.bounds.min.y),
                                ImVec2(cb.bounds.max.x, cb.bounds.max.y));
                hasBounds = true;
                break;
            }
        }
        if (hasBounds) {
            bounds.Expand(80.0f);
            if (m_pendingAutoFitOnEntry) {
                m_pendingAutoFitOnEntry = false;
                ImVec2 canvasSize = (m_windowSize.x > 4.0f && m_windowSize.y > 4.0f) ? m_windowSize : ed::GetScreenSize();
                if (!std::isfinite(canvasSize.x) || canvasSize.x <= 4.0f) canvasSize.x = 800.0f;
                if (!std::isfinite(canvasSize.y) || canvasSize.y <= 4.0f) canvasSize.y = 600.0f;
                const ImVec2 center = bounds.GetCenter();
                ed::SetViewState(ImVec2(center.x - canvasSize.x * 0.5f, center.y - canvasSize.y * 0.5f), 1.0f);
                m_lastZoom = 1.0f;
            } else {
                const float navDuration = switchedScope ? 0.0f : -1.0f;
                if (navDuration != 0.0f) {
                    m_navigationAnimationUntil = glfwGetTime() + static_cast<double>(ed::GetStyle().ScrollDuration);
                }
                ed::NavigateTo(bounds, /*zoomIn=*/false, navDuration);
                if (navDuration == 0.0f) {
                    ImVec2 sc(0.0f, 0.0f);
                    float zm = 1.0f;
                    ed::GetViewState(&sc, &zm);
                    ed::SetViewState(sc, zm);
                }
            }
        }
    }
    ed::SetCurrentEditor(prevCtx);
    if (switchedScope) {
        syncActiveCameraToState();
    }
}

void FactoryNodeEditor::selectNodes(const std::vector<uint64_t>& nodeIds, bool append) {
    if (!m_context || !m_graph) return;
    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(m_context);
    if (!append) {
        ed::ClearSelection();
    }
    for (uint64_t nid : nodeIds) {
        if (const Node* n = m_graph->getNode(nid); n != nullptr && n->subgraph_id == m_activeSubgraphId) {
            ed::SelectNode(IdUtils::toNodeId(nid), /*append=*/true);
        }
    }
    syncSelectionCache();
    ed::SetCurrentEditor(prevCtx);
}


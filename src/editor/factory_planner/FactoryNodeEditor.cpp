#define IMGUI_DEFINE_MATH_OPERATORS
#include "FactoryNodeEditor.h"
#include "FactoryNodeEditorInternal.h"
#include "imgui.h"
#include "imgui_node_editor.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "common/IdUtils.h"
#include "core/graph/NodeLayout.h"
#include "editor/Theme.h"
#include "services/IconCache.h"
#include "services/NotificationManager.h"
#include "services/ProjectIo.h"
#include "services/SettingsManager.h"

namespace ed = ax::NodeEditor;
using namespace factory_editor_internal;

const gamedata::RecipeSearchIndex& FactoryNodeEditor::recipeSearchIndex() const {
    static const gamedata::RecipeSearchIndex kEmptyIndex;
    return m_recipeSearchIndex ? *m_recipeSearchIndex : kEmptyIndex;
}

void FactoryNodeEditor::initializeEditorContextAndStyle() {
    m_nextAutosaveTime = std::chrono::steady_clock::now() +
                       std::chrono::minutes(std::max(1, SettingsManager::instance().getSettings().autoSaveIntervalMinutes));

    ed::Config cfg = ed::Config();
    cfg.DisableInternalFitView = true;
    const AppSettings& initSettings = SettingsManager::instance().getSettings();
    cfg.ShowGrid = initSettings.showGrid;
    cfg.SnapToGrid = initSettings.snapToGrid;
    cfg.GridSnapSize = grid_snap::clampGridSnapSize(initSettings.gridSnapSize);
    cfg.SnapModifierMode = initSettings.snapModifierMode;
    cfg.NavigateButtonIndex = initSettings.navigationButtonIndex;
    cfg.LinkStyle = initSettings.linkStyle;
    m_context = ed::CreateEditor(&cfg);
    ed::SetCurrentEditor(m_context);

    auto& ed_style = ed::GetStyle();
    ed_style.NodePadding = ImVec4(0.0f, 0.0f, 0.0f, 0.0f);
    ed_style.NodeRounding = 5.0f;
    ed_style.PinRounding = 0.0f;
    ed_style.NodeBorderWidth = 1.0f;
    ed_style.HoveredNodeBorderWidth = 1.5f;
    ed_style.HoverNodeBorderOffset = ed_style.NodeBorderWidth;
    ed_style.SelectedNodeBorderWidth = 1.5f;
    ed_style.SelectedNodeBorderOffset = ed_style.NodeBorderWidth;
    ed_style.PinRadius = 0.0f;
    ed_style.PivotAlignment = ImVec2(0.5f, 0.5f);
    m_lastRenderedDensity = SettingsManager::instance().getSettings().nodeDensity;

    ed_style.FlowDuration = 6.0f;
}

void FactoryNodeEditor::finalizeEditorInitialization(
    const SubgraphCamera& loadedRootCamera,
    bool hasLoadedRootCamera,
    bool applyRootCameraToEditor,
    const FactorySolver::SolverResult* precomputedSolveResult) {
    // Initialize Root camera from loaded file (or default origin for brand-new projects)
    if (hasLoadedRootCamera && loadedRootCamera.initialized) {
        m_rootCamera = loadedRootCamera;
    } else {
        m_rootCamera = SubgraphCamera{Vec2{0.0f, 0.0f}, 1.0f, /*initialized=*/true};
    }

    // Sync active subgraph scope, history, ancestor fallback chain, and active camera (§7.1, §9.1, S16)
    m_activeSubgraphId = m_graph->getActiveSubgraphId();
    if (m_activeSubgraphId != kRootSubgraphId && m_graph->getSubgraph(m_activeSubgraphId) == nullptr) {
        m_activeSubgraphId = kRootSubgraphId;
        m_graph->setActiveSubgraphId(kRootSubgraphId);
    }
    m_navHistory.reset(m_activeSubgraphId);
    refreshAncestorFallbackChain();

    if (m_activeSubgraphId != kRootSubgraphId) {
        const Subgraph* activeSg = m_graph->getSubgraph(m_activeSubgraphId);
        if (activeSg && activeSg->camera.initialized) {
            const ImVec2 sc(activeSg->camera.scroll.isFinite() ? activeSg->camera.scroll.x : 0.0f,
                            activeSg->camera.scroll.isFinite() ? activeSg->camera.scroll.y : 0.0f);
            const float zm = (std::isfinite(activeSg->camera.zoom) && activeSg->camera.zoom > 0.0f)
                ? activeSg->camera.zoom : 1.0f;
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
    } else {
        if (applyRootCameraToEditor && hasLoadedRootCamera && m_rootCamera.initialized) {
            const ImVec2 sc(m_rootCamera.scroll.isFinite() ? m_rootCamera.scroll.x : 0.0f,
                            m_rootCamera.scroll.isFinite() ? m_rootCamera.scroll.y : 0.0f);
            const float zm = (std::isfinite(m_rootCamera.zoom) && m_rootCamera.zoom > 0.0f)
                ? m_rootCamera.zoom : 1.0f;
            ed::SetViewState(sc, zm);
            m_lastZoom = zm;
        } else {
            ImVec2 rootScroll(0.0f, 0.0f);
            float rootZoom = 1.0f;
            ed::GetViewState(&rootScroll, &rootZoom);
            if (std::isfinite(rootZoom) && rootZoom > 0.0f) {
                m_lastZoom = rootZoom;
            }
        }
    }

    // Register package with IconCache and ensure RecipeSearchIndex is available.
    m_iconPackageId = IconCache::instance().registerPackage(m_graph->getGameData());
    m_resolvedTotalsSectionDefs = resolveTotalsSections(m_graph->getGameData());
    m_customPanelCaches.assign(m_graph->getGameData().panels.size(), CachedScopedPanel{});
    if (!m_recipeSearchIndex) {
        const auto indexStart = std::chrono::steady_clock::now();
        m_recipeSearchIndex = std::make_shared<const gamedata::RecipeSearchIndex>(
            gamedata::RecipeSearchIndex::build(m_graph->getGameData()));
        const double indexMs = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - indexStart).count();
        LOG(INFO) << "Built RecipeSearchIndex for " << m_recipeSearchIndex->recipeCount()
                  << " recipes in " << indexMs << " ms.";
    }

    // Initialize quadtree dynamically based on graph nodes or default minimum size
    rebuildQuadtree();

    if (precomputedSolveResult != nullptr && m_solver) {
        m_debugInfo.lastTotalSolveDurationMs = precomputedSolveResult->total_solve_time_ms;
        m_debugInfo.lastSetupSolveDurationMs = precomputedSolveResult->setup_time_ms;
        m_debugInfo.lastSolverDurationMs = precomputedSolveResult->solve_time_ms;
        m_debugInfo.lastUpdateFactoryDurationMs = precomputedSolveResult->update_factory_time_ms;
        m_debugInfo.lastSolverResult = precomputedSolveResult->status;
        m_debugInfo.lastSolverStatus = m_solver->getLastSolverStatus();
        ++m_solveGen;
    } else {
        if (!m_solver) {
            m_solver = std::make_unique<FactorySolver>();
        }
        runSolve(/*updateDebugTiming=*/true);
    }

    m_quadtreeNeedsRebuild = true;
}

FactoryNodeEditor::FactoryNodeEditor(const GameData& game_data, const std::filesystem::path &projectFilePath, std::string title)
    : FactoryNodeEditor(FactoryGraph::makeSharedGameData(game_data), projectFilePath, std::move(title)) {}

FactoryNodeEditor::FactoryNodeEditor(std::shared_ptr<const GameData> game_data, const std::filesystem::path &projectFilePath, std::string title)
    : m_editorName(std::move(title)), m_projectFilePath(projectFilePath), m_selectedPortId(static_cast<uint64_t>(-1)), m_contextNodeId(0), m_contextPinId(0),
      m_contextLinkId(0), m_contextWaypointLinkId(0), m_undoRedoManager(SettingsManager::instance().getSettings().maxUndoHistory) {
    try {
        VLOG(1) << "Initializing FactoryNodeEditor for project: " << projectFilePath;
        m_graph = std::make_unique<FactoryGraph>(std::move(game_data));
        m_solver = std::make_unique<FactorySolver>();

        initializeEditorContextAndStyle();

        SubgraphCamera loadedRootCamera;
        bool loadedProjectFromFile = false;
        if (std::filesystem::exists(projectFilePath)) {
            if (!ProjectIO::loadProject(projectFilePath, *m_graph, nullptr, &loadedRootCamera)) {
                m_loadedSuccessfully = false;
            } else {
                loadedProjectFromFile = true;
            }
        }

        finalizeEditorInitialization(
            loadedRootCamera,
            loadedProjectFromFile,
            /*applyRootCameraToEditor=*/false,
            /*precomputedSolveResult=*/nullptr);

        if (m_loadedSuccessfully) {
            LOG(INFO) << "FactoryNodeEditor initialized successfully for project: " << projectFilePath;
        } else {
            LOG(WARNING) << "FactoryNodeEditor failed to load project: " << projectFilePath;
        }
    } catch (const std::exception &e) {
        m_loadedSuccessfully = false;
        LOG(ERROR) << "Exception initializing FactoryNodeEditor: " << e.what();
        NotificationManager::instance().addNotification(
            "Error Initializing Editor",
            "An error occurred while initializing the editor: " + std::string(e.what()),
            NotificationType::Error
        );
    }
}

FactoryNodeEditor::FactoryNodeEditor(PreparedProject&& prepared)
    : m_editorName(std::move(prepared.title)),
      m_projectFilePath(std::move(prepared.project_file_path)),
      m_selectedPortId(static_cast<uint64_t>(-1)),
      m_contextNodeId(0),
      m_contextPinId(0),
      m_contextLinkId(0),
      m_contextWaypointLinkId(0),
      m_undoRedoManager(SettingsManager::instance().getSettings().maxUndoHistory) {
    try {
        VLOG(1) << "Initializing FactoryNodeEditor from PreparedProject: " << m_projectFilePath;
        m_loadedPack = std::move(prepared.pack);
        if (m_loadedPack && m_loadedPack->recipe_search_index) {
            m_recipeSearchIndex = m_loadedPack->recipe_search_index;
        }

        m_graph = std::move(prepared.graph);
        if (!m_graph) {
            if (m_loadedPack && m_loadedPack->game_data) {
                m_graph = std::make_unique<FactoryGraph>(m_loadedPack->game_data);
            } else {
                m_loadedSuccessfully = false;
                return;
            }
        }

        m_solver = std::move(prepared.solver);
        const bool hasPrecomputedSolve = (m_solver != nullptr);

        initializeEditorContextAndStyle();

        for (const auto& warn : prepared.load_warnings) {
            NotificationManager::instance().addNotification(
                "Project Load Warning",
                warn,
                NotificationType::Warning);
        }

        finalizeEditorInitialization(
            prepared.root_camera,
            prepared.root_camera.initialized,
            /*applyRootCameraToEditor=*/true,
            hasPrecomputedSolve ? &prepared.initial_solve_result : nullptr);

        if (m_loadedSuccessfully) {
            LOG(INFO) << "FactoryNodeEditor initialized from PreparedProject: " << m_projectFilePath;
        }
    } catch (const std::exception& e) {
        m_loadedSuccessfully = false;
        LOG(ERROR) << "Exception initializing FactoryNodeEditor from PreparedProject: " << e.what();
        NotificationManager::instance().addNotification(
            "Error Initializing Editor",
            "An error occurred while initializing the editor: " + std::string(e.what()),
            NotificationType::Error
        );
    }
}

FactoryNodeEditor::~FactoryNodeEditor() {
    // Stop and join any in-flight Production Generator worker before tearing down graph/pack state
    shutdownGeneratorWorker();
    m_generator.reset();

    // Clear graph and solver before releasing cached pack references
    if (m_graph) m_graph->clear();
    m_graph.reset();
    m_solver = nullptr;
    m_recipeSearchIndex.reset();
    m_loadedPack.reset();

    // Destroy node editor context
    if (m_context) {
        ed::SetCurrentEditor(m_context);
        ed::DestroyEditor(m_context);
        m_context = nullptr;
        ed::SetCurrentEditor(nullptr);
    }

    // Reset other state
    m_nodeQuadtree = nullptr;
    m_contextNodeId = 0;
    m_contextPinId = 0;
    m_contextLinkId = 0;
    m_quadtreeNeedsRebuild = false;
    LOG(INFO) << "FactoryNodeEditor destroyed for project: " << m_projectFilePath;
}

void FactoryNodeEditor::runSolve(bool updateDebugTiming) {
    if (!m_solver || !m_graph) return;
    FactorySolver::SolverResult result = m_solver->solve(*m_graph);
    if (updateDebugTiming) {
        m_debugInfo.lastTotalSolveDurationMs = result.total_solve_time_ms;
        m_debugInfo.lastSetupSolveDurationMs = result.setup_time_ms;
        m_debugInfo.lastSolverDurationMs = result.solve_time_ms;
        m_debugInfo.lastUpdateFactoryDurationMs = result.update_factory_time_ms;
        m_debugInfo.lastSolverResult = result.status;
        m_debugInfo.lastSolverStatus = m_solver->getLastSolverStatus();
    }
    ++m_solveGen;
}


void FactoryNodeEditor::ensureCanvasViewFresh() const {
    if (!m_graph) {
        m_cachedCanvasView = SubgraphCanvasView{};
        m_cardViewIndexBySubgraphId.clear();
        m_portalViewIndexByPeerPortId.clear();
        m_visualLinkIndexByKey.clear();
        m_canvasViewValid = true;
        return;
    }

    const uint64_t effectiveActive =
        (m_activeSubgraphId != kRootSubgraphId && m_graph->getSubgraph(m_activeSubgraphId) == nullptr)
            ? kRootSubgraphId
            : m_activeSubgraphId;
    const uint64_t topoGen = m_graph->getTopologyGen();
    const uint64_t geomGen = m_graph->getGeometryGen();
    const NodeDensity density = SettingsManager::instance().getSettings().nodeDensity;

    if (m_canvasViewValid &&
        m_canvasViewTopologyGen == topoGen &&
        m_canvasViewGeometryGen == geomGen &&
        m_canvasViewSolveGen == m_solveGen &&
        m_canvasViewActiveSubgraphId == effectiveActive &&
        m_canvasViewDensity == density) {
        return;
    }

    const float portalWidthHint = (density == NodeDensity::Minimal)
        ? NodeLayoutMetrics::kTerminalWidthCompact
        : NodeLayoutMetrics::kTerminalWidthDefault;

    m_cachedCanvasView = buildSubgraphCanvasView(*m_graph, m_solver.get(), effectiveActive, portalWidthHint);

    m_cardViewIndexBySubgraphId.clear();
    m_cardViewIndexBySubgraphId.reserve(m_cachedCanvasView.subgraph_cards.size());
    for (size_t i = 0; i < m_cachedCanvasView.subgraph_cards.size(); ++i) {
        m_cardViewIndexBySubgraphId[m_cachedCanvasView.subgraph_cards[i].subgraph_id] = i;
    }

    m_portalViewIndexByPeerPortId.clear();
    m_portalViewIndexByPeerPortId.reserve(m_cachedCanvasView.portals.size());
    for (size_t i = 0; i < m_cachedCanvasView.portals.size(); ++i) {
        m_portalViewIndexByPeerPortId[m_cachedCanvasView.portals[i].peer_port_id] = i;
    }

    m_visualLinkIndexByKey.clear();
    m_visualLinkIndexByKey.reserve(m_cachedCanvasView.visual_links.size());
    for (size_t i = 0; i < m_cachedCanvasView.visual_links.size(); ++i) {
        m_visualLinkIndexByKey[m_cachedCanvasView.visual_links[i].key] = i;
    }

    m_canvasViewTopologyGen = topoGen;
    m_canvasViewGeometryGen = geomGen;
    m_canvasViewSolveGen = m_solveGen;
    m_canvasViewActiveSubgraphId = effectiveActive;
    m_canvasViewDensity = density;
    m_canvasViewValid = true;
    ++m_canvasViewRebuildCount;
}

const SubgraphCardView* FactoryNodeEditor::findCachedSubgraphCardView(uint64_t subgraphId) const {
    auto it = m_cardViewIndexBySubgraphId.find(subgraphId);
    if (it == m_cardViewIndexBySubgraphId.end() || it->second >= m_cachedCanvasView.subgraph_cards.size()) {
        return nullptr;
    }
    return &m_cachedCanvasView.subgraph_cards[it->second];
}

const BoundaryPortalView* FactoryNodeEditor::findCachedPortalView(uint64_t peerPortId) const {
    auto it = m_portalViewIndexByPeerPortId.find(peerPortId);
    if (it == m_portalViewIndexByPeerPortId.end() || it->second >= m_cachedCanvasView.portals.size()) {
        return nullptr;
    }
    return &m_cachedCanvasView.portals[it->second];
}

const VisualLinkView* FactoryNodeEditor::findCachedVisualLinkView(const CrossingWaypointKey& key) const {
    auto it = m_visualLinkIndexByKey.find(key);
    if (it == m_visualLinkIndexByKey.end() || it->second >= m_cachedCanvasView.visual_links.size()) {
        return nullptr;
    }
    return &m_cachedCanvasView.visual_links[it->second];
}

ed::PinId FactoryNodeEditor::resolveVisualEndpointPinId(const VisualEndpointKey& ep) const {
    switch (ep.kind) {
        case VisualEndpointKind::RealPort:
            return IdUtils::toPinId(ep.id);
        case VisualEndpointKind::SubgraphProxyPin: {
            const uint64_t internId = m_subgraphHandles.internProxyPin(
                ProxyPinHandleKey{ep.id, ep.is_output, ep.resource_key});
            return IdUtils::toProxyPinId(internId);
        }
        case VisualEndpointKind::BoundaryPortal:
            return IdUtils::toPortalPinId(ep.id);
    }
    return ed::PinId::Invalid;
}

std::optional<Rect> FactoryNodeEditor::resolveVisualEndpointPinEdge(
    const VisualEndpointKey& ep,
    NodeDensity density) const {
    if (!m_graph) return std::nullopt;
    switch (ep.kind) {
        case VisualEndpointKind::RealPort: {
            const Port* p = m_graph->getPort(ep.id);
            if (!p) return std::nullopt;
            const Node* n = m_graph->getNode(p->node_id);
            if (!n || !n->position.isFinite()) return std::nullopt;
            const ImVec2 sz = resolveNodeSizeForBounds(*n, *m_graph);
            const float edgeX = ep.is_output ? (n->position.x + sz.x) : n->position.x;
            return Rect(edgeX, n->position.y, edgeX, n->position.y + sz.y);
        }
        case VisualEndpointKind::SubgraphProxyPin: {
            const Subgraph* sg = m_graph->getSubgraph(ep.id);
            const SubgraphCardView* card = findCachedSubgraphCardView(ep.id);
            if (!sg || !card || !sg->position.isFinite()) return std::nullopt;
            const NodeLayout layout = computeSubgraphCardLayout(*card, density);
            const float edgeX = ep.is_output ? (sg->position.x + layout.size.x) : sg->position.x;
            return Rect(edgeX, sg->position.y, edgeX, sg->position.y + layout.size.y);
        }
        case VisualEndpointKind::BoundaryPortal: {
            const BoundaryPortalView* portal = findCachedPortalView(ep.id);
            if (!portal || !portal->position.isFinite()) return std::nullopt;
            const NodeLayout layout = computePortalCardLayout(*portal, density);
            const float edgeX = ep.is_output ? (portal->position.x + layout.size.x) : portal->position.x;
            return Rect(edgeX, portal->position.y, edgeX, portal->position.y + layout.size.y);
        }
    }
    return std::nullopt;
}

void FactoryNodeEditor::syncSelectionCache() {
    if (!m_context) return;
    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    if (prevCtx != m_context) {
        ed::SetCurrentEditor(m_context);
    }
    std::vector<uint64_t> nextNodes;
    std::vector<uint64_t> nextSubgraphs;
    std::vector<uint64_t> nextPortals;
    std::vector<uint64_t> nextLinks;
    std::vector<uint64_t> nextVisualLinks;
    const int selCount = ed::GetSelectedObjectCount();
    if (selCount > 0) {
        std::vector<ed::NodeId> selEdNodes(static_cast<size_t>(selCount));
        const int numNodes = ed::GetSelectedNodes(selEdNodes.data(), selCount);
        for (int i = 0; i < numNodes; ++i) {
            switch (IdUtils::classifyNodeId(selEdNodes[i])) {
                case IdUtils::NodeIdKind::RealNode: {
                    const uint64_t nid = IdUtils::fromNodeId(selEdNodes[i]);
                    if (m_graph && m_graph->getNode(nid) != nullptr) {
                        nextNodes.push_back(nid);
                    }
                    break;
                }
                case IdUtils::NodeIdKind::SubgraphCard: {
                    const uint64_t sgId = IdUtils::fromSubgraphNodeId(selEdNodes[i]);
                    if (m_graph && m_graph->getSubgraph(sgId) != nullptr) {
                        nextSubgraphs.push_back(sgId);
                    }
                    break;
                }
                case IdUtils::NodeIdKind::BoundaryPortal: {
                    const uint64_t peerPortId = IdUtils::fromPortalNodeId(selEdNodes[i]);
                    if (m_graph && m_graph->getPort(peerPortId) != nullptr) {
                        nextPortals.push_back(peerPortId);
                    }
                    break;
                }
                case IdUtils::NodeIdKind::Unknown:
                    break;
            }
        }
        auto sortDedup = [](std::vector<uint64_t>& v) {
            std::sort(v.begin(), v.end());
            v.erase(std::unique(v.begin(), v.end()), v.end());
        };
        sortDedup(nextNodes);
        sortDedup(nextSubgraphs);
        sortDedup(nextPortals);

        std::vector<ed::LinkId> selEdLinks(static_cast<size_t>(selCount));
        const int numLinks = ed::GetSelectedLinks(selEdLinks.data(), selCount);
        for (int i = 0; i < numLinks; ++i) {
            switch (IdUtils::classifyLinkId(selEdLinks[i])) {
                case IdUtils::LinkIdKind::RealLink: {
                    const uint64_t lid = IdUtils::fromLinkId(selEdLinks[i]);
                    if (m_graph && m_graph->getConnection(lid) != nullptr) {
                        nextLinks.push_back(lid);
                    }
                    break;
                }
                case IdUtils::LinkIdKind::VisualLink: {
                    const uint64_t internId = IdUtils::fromVisualLinkId(selEdLinks[i]);
                    if (m_subgraphHandles.findVisualLink(internId) != nullptr) {
                        nextVisualLinks.push_back(internId);
                    }
                    break;
                }
                case IdUtils::LinkIdKind::Unknown:
                    break;
            }
        }
        sortDedup(nextLinks);
        sortDedup(nextVisualLinks);
    }
    if (prevCtx != m_context) {
        ed::SetCurrentEditor(prevCtx);
    }

    if (nextNodes != m_selectedNodeIds ||
        nextSubgraphs != m_selectedSubgraphIds ||
        nextPortals != m_selectedPortalIds ||
        nextLinks != m_selectedLinkIds ||
        nextVisualLinks != m_selectedVisualLinkIds) {
        m_selectedNodeIds = std::move(nextNodes);
        m_selectedSubgraphIds = std::move(nextSubgraphs);
        m_selectedPortalIds = std::move(nextPortals);
        m_selectedLinkIds = std::move(nextLinks);
        m_selectedVisualLinkIds = std::move(nextVisualLinks);
        ++m_selectionGen;
    }
}

void FactoryNodeEditor::pruneDeletedSelectionIds() {
    if (!m_graph) return;
    bool changed = false;
    auto nodeEnd = std::remove_if(m_selectedNodeIds.begin(), m_selectedNodeIds.end(),
                                  [this](uint64_t nid) { return m_graph->getNode(nid) == nullptr; });
    if (nodeEnd != m_selectedNodeIds.end()) {
        m_selectedNodeIds.erase(nodeEnd, m_selectedNodeIds.end());
        changed = true;
    }
    auto sgEnd = std::remove_if(m_selectedSubgraphIds.begin(), m_selectedSubgraphIds.end(),
                                [this](uint64_t sgId) { return m_graph->getSubgraph(sgId) == nullptr; });
    if (sgEnd != m_selectedSubgraphIds.end()) {
        m_selectedSubgraphIds.erase(sgEnd, m_selectedSubgraphIds.end());
        changed = true;
    }
    auto portalEnd = std::remove_if(m_selectedPortalIds.begin(), m_selectedPortalIds.end(),
                                    [this](uint64_t pid) { return m_graph->getPort(pid) == nullptr; });
    if (portalEnd != m_selectedPortalIds.end()) {
        m_selectedPortalIds.erase(portalEnd, m_selectedPortalIds.end());
        changed = true;
    }
    auto linkEnd = std::remove_if(m_selectedLinkIds.begin(), m_selectedLinkIds.end(),
                                  [this](uint64_t lid) { return m_graph->getConnection(lid) == nullptr; });
    if (linkEnd != m_selectedLinkIds.end()) {
        m_selectedLinkIds.erase(linkEnd, m_selectedLinkIds.end());
        changed = true;
    }
    if (changed) {
        ++m_selectionGen;
    }
}

void FactoryNodeEditor::ensureProblemsCacheFresh() const {
    if (!m_graph || !m_solver) return;
    const uint64_t topoGen = m_graph->getTopologyGen();
    if (topoGen == m_problemsCacheTopologyGen && m_solveGen == m_problemsCacheSolveGen) {
        return;
    }
    m_cachedProblems = collectProblems(*m_graph, *m_solver);
    m_cachedProblemCounts = countProblems(m_cachedProblems);
    m_problemsCacheTopologyGen = topoGen;
    m_problemsCacheSolveGen = m_solveGen;
    ++m_problemsRecomputeCount;
}

void FactoryNodeEditor::ensureExplorerCacheFresh() const {
    if (!m_graph || !m_solver) return;
    const uint64_t topoGen = m_graph->getTopologyGen();
    const std::string_view curQuery(m_explorerSearchBuf);
    if (topoGen == m_explorerCacheTopologyGen &&
        m_solveGen == m_explorerCacheSolveGen &&
        curQuery == m_explorerCacheQuery) {
        return;
    }
    m_cachedExplorerRows = filterExplorerNodes(*m_graph, *m_solver, curQuery);
    m_cachedExplorerTree = buildExplorerTree(*m_graph, *m_solver, curQuery);
    m_explorerCacheTopologyGen = topoGen;
    m_explorerCacheSolveGen = m_solveGen;
    m_explorerCacheQuery = std::string(curQuery);
    ++m_explorerRecomputeCount;
}

const ExplorerTree& FactoryNodeEditor::getCachedExplorerTree() const {
    ensureExplorerCacheFresh();
    return m_cachedExplorerTree;
}

std::vector<uint64_t> FactoryNodeEditor::collectExpandedSelectedNodeIds(bool recipeOnlyForSubgraphs) const {
    std::vector<uint64_t> out;
    if (!m_graph) return out;
    std::unordered_set<uint64_t> seen;
    out.reserve(m_selectedNodeIds.size() + m_selectedSubgraphIds.size() * 8);
    for (uint64_t nid : m_selectedNodeIds) {
        if (seen.insert(nid).second && m_graph->getNode(nid) != nullptr) {
            out.push_back(nid);
        }
    }
    for (uint64_t sgId : m_selectedSubgraphIds) {
        if (m_graph->getSubgraph(sgId) == nullptr) continue;
        for (uint64_t nid : m_graph->collectSubgraphDescendantNodes(sgId)) {
            if (!seen.insert(nid).second) continue;
            const Node* n = m_graph->getNode(nid);
            if (!n) continue;
            if (recipeOnlyForSubgraphs && n->isVirtualTerminal()) continue;
            out.push_back(nid);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

size_t FactoryNodeEditor::getExpandedSelectedNodeCount() const {
    if (!m_graph) return 0;
    if (m_selectedSubgraphIds.empty()) {
        return m_selectedNodeIds.size();
    }
    const uint64_t topoGen = m_graph->getTopologyGen();
    if (topoGen == m_expandedSelCountTopoGen && m_selectionGen == m_expandedSelCountSelGen) {
        return m_cachedExpandedSelCount;
    }
    std::unordered_set<uint64_t> seen;
    seen.reserve(m_selectedNodeIds.size() + m_selectedSubgraphIds.size() * 16);
    for (uint64_t nid : m_selectedNodeIds) {
        if (m_graph->getNode(nid) != nullptr) {
            seen.insert(nid);
        }
    }
    for (uint64_t sgId : m_selectedSubgraphIds) {
        if (m_graph->getSubgraph(sgId) == nullptr) continue;
        for (uint64_t nid : m_graph->collectSubgraphDescendantNodes(sgId)) {
            if (m_graph->getNode(nid) != nullptr) {
                seen.insert(nid);
            }
        }
    }
    m_cachedExpandedSelCount = seen.size();
    m_expandedSelCountTopoGen = topoGen;
    m_expandedSelCountSelGen = m_selectionGen;
    ++m_expandedSelCountRecomputeCount;
    return m_cachedExpandedSelCount;
}

void FactoryNodeEditor::ensureSharedInspectorCacheFresh() const {
    if (!m_graph) return;
    const uint64_t topoGen = m_graph->getTopologyGen();
    if (topoGen == m_sharedCacheTopologyGen &&
        m_solveGen == m_sharedCacheSolveGen &&
        m_selectionGen == m_sharedCacheSelectionGen) {
        return;
    }
    if (m_selectedSubgraphIds.empty()) {
        m_cachedSharedInspector = computeSharedInspectorData(*m_graph, m_selectedNodeIds);
    } else {
        const std::vector<uint64_t> expanded =
            collectExpandedSelectedNodeIds(/*recipeOnlyForSubgraphs=*/true);
        m_cachedSharedInspector = computeSharedInspectorData(*m_graph, expanded);
    }
    m_sharedCacheTopologyGen = topoGen;
    m_sharedCacheSolveGen = m_solveGen;
    m_sharedCacheSelectionGen = m_selectionGen;
}

void FactoryNodeEditor::ensureSubgraphInnerBulkCacheFresh(uint64_t subgraphId) const {
    if (!m_graph) return;
    const uint64_t topoGen = m_graph->getTopologyGen();
    if (topoGen == m_subgraphInnerBulkTopoGen &&
        m_solveGen == m_subgraphInnerBulkSolveGen &&
        subgraphId == m_subgraphInnerBulkSubgraphId) {
        return;
    }
    const std::vector<uint64_t> allDesc = m_graph->collectSubgraphDescendantNodes(subgraphId);
    m_subgraphInnerBulkTotalNodes = allDesc.size();
    std::vector<uint64_t> recipeIds;
    recipeIds.reserve(allDesc.size());
    for (uint64_t nid : allDesc) {
        const Node* n = m_graph->getNode(nid);
        if (n && !n->isVirtualTerminal()) {
            recipeIds.push_back(nid);
        }
    }
    m_cachedSubgraphInnerBulk = computeSharedInspectorData(*m_graph, recipeIds);
    m_subgraphInnerBulkTopoGen = topoGen;
    m_subgraphInnerBulkSolveGen = m_solveGen;
    m_subgraphInnerBulkSubgraphId = subgraphId;
}

void FactoryNodeEditor::setTotalsScope(TotalsScope scope) {
    if (m_totalsScope == scope) {
        return;
    }
    m_totalsScope = scope;
}

void FactoryNodeEditor::ensureScopedPanelCacheFresh(
    CachedScopedPanel& cache,
    std::span<const gamedata::PanelSectionDef> sectionDefs) const {
    if (!m_graph || !m_solver) return;
    const uint64_t topoGen = m_graph->getTopologyGen();
    const uint64_t globRev = m_graph->getGlobalsRevision();
    const bool selectionMatches =
        (m_totalsScope != TotalsScope::Selection) || (cache.selectionGen == m_selectionGen);
    const bool subgraphMatches =
        (m_totalsScope != TotalsScope::Subgraph) || (cache.activeSubgraphId == m_activeSubgraphId);
    if (cache.valid &&
        cache.topologyGen == topoGen &&
        cache.solveGen == m_solveGen &&
        cache.globalsRevision == globRev &&
        cache.scope == m_totalsScope &&
        selectionMatches &&
        subgraphMatches) {
        return;
    }
    if (m_totalsScope == TotalsScope::Selection) {
        const std::vector<uint64_t> expandedSel =
            collectExpandedSelectedNodeIds(/*recipeOnlyForSubgraphs=*/false);
        cache.data = computeScopedTotals(*m_graph, *m_solver, TotalsScope::Selection, expandedSel, sectionDefs);
    } else if (m_totalsScope == TotalsScope::Subgraph) {
        if (m_activeSubgraphId == kRootSubgraphId) {
            cache.data = computeScopedTotals(*m_graph, *m_solver, TotalsScope::Project, {}, sectionDefs);
        } else {
            const std::vector<uint64_t> sgNodes =
                m_graph->collectSubgraphDescendantNodes(m_activeSubgraphId);
            cache.data = computeScopedTotals(*m_graph, *m_solver, TotalsScope::Subgraph, {}, sectionDefs, sgNodes);
        }
    } else {
        cache.data = computeScopedTotals(*m_graph, *m_solver, TotalsScope::Project, {}, sectionDefs);
    }
    cache.topologyGen = topoGen;
    cache.solveGen = m_solveGen;
    cache.globalsRevision = globRev;
    cache.selectionGen = m_selectionGen;
    cache.activeSubgraphId = m_activeSubgraphId;
    cache.scope = m_totalsScope;
    cache.valid = true;
    ++cache.recomputeCount;
}

void FactoryNodeEditor::ensureTotalsCacheFresh() const {
    ensureScopedPanelCacheFresh(m_totalsCache, m_resolvedTotalsSectionDefs);
}

void FactoryNodeEditor::ensureCustomPanelCacheFresh(size_t panelIndex) const {
    if (!m_graph) return;
    const auto& panels = m_graph->getGameData().panels;
    if (panelIndex >= panels.size()) return;
    if (m_customPanelCaches.size() != panels.size()) {
        m_customPanelCaches.assign(panels.size(), CachedScopedPanel{});
    }
    ensureScopedPanelCacheFresh(m_customPanelCaches[panelIndex], panels[panelIndex].sections);
}

const ScopedTotalsResult& FactoryNodeEditor::getCachedTotals() const {
    ensureTotalsCacheFresh();
    return m_totalsCache.data;
}

const ScopedTotalsResult& FactoryNodeEditor::getCachedCustomPanel(size_t panelIndex) const {
    static const ScopedTotalsResult kEmpty;
    if (!m_graph || panelIndex >= m_graph->getGameData().panels.size()) {
        return kEmpty;
    }
    ensureCustomPanelCacheFresh(panelIndex);
    return m_customPanelCaches[panelIndex].data;
}

size_t FactoryNodeEditor::getCustomPanelRecomputeCount(size_t panelIndex) const {
    if (panelIndex >= m_customPanelCaches.size()) {
        return 0;
    }
    return m_customPanelCaches[panelIndex].recomputeCount;
}

const GroupBreakdownTooltipData& FactoryNodeEditor::getOrComputeGroupTooltip(
    int panelSlot,
    size_t sectionIndex,
    const gamedata::PanelSectionDef& secDef,
    const GroupBreakdownRow& row) const {
    const uint64_t topoGen = m_graph ? m_graph->getTopologyGen() : 0;
    const uint64_t globRev = m_graph ? m_graph->getGlobalsRevision() : 0;
    const bool selectionMatches =
        (m_totalsScope != TotalsScope::Selection) || (m_groupTooltipCache.selectionGen == m_selectionGen);
    const bool subgraphMatches =
        (m_totalsScope != TotalsScope::Subgraph) || (m_groupTooltipCache.activeSubgraphId == m_activeSubgraphId);
    if (m_groupTooltipCache.valid &&
        m_groupTooltipCache.topologyGen == topoGen &&
        m_groupTooltipCache.solveGen == m_solveGen &&
        m_groupTooltipCache.globalsRevision == globRev &&
        m_groupTooltipCache.scope == m_totalsScope &&
        selectionMatches &&
        subgraphMatches &&
        m_groupTooltipCache.panelSlot == panelSlot &&
        m_groupTooltipCache.sectionIndex == sectionIndex &&
        m_groupTooltipCache.bucketKey == row.bucket_key) {
        return m_groupTooltipCache.data;
    }

    if (m_graph && m_solver) {
        m_groupTooltipCache.data = computeGroupBreakdownTooltip(*m_graph, *m_solver, secDef, row);
    } else {
        m_groupTooltipCache.data = GroupBreakdownTooltipData{};
    }
    m_groupTooltipCache.topologyGen = topoGen;
    m_groupTooltipCache.solveGen = m_solveGen;
    m_groupTooltipCache.globalsRevision = globRev;
    m_groupTooltipCache.selectionGen = m_selectionGen;
    m_groupTooltipCache.activeSubgraphId = m_activeSubgraphId;
    m_groupTooltipCache.scope = m_totalsScope;
    m_groupTooltipCache.panelSlot = panelSlot;
    m_groupTooltipCache.sectionIndex = sectionIndex;
    m_groupTooltipCache.bucketKey = row.bucket_key;
    m_groupTooltipCache.valid = true;
    ++m_groupTooltipRecomputeCount;
    return m_groupTooltipCache.data;
}

bool FactoryNodeEditor::hasAnyGlobalsSectionInTotals() const {
    if (!m_graph) return false;
    const auto& gd = m_graph->getGameData();
    const auto& globals = m_graph->getResolvedGlobals();
    for (const auto& sec : m_resolvedTotalsSectionDefs) {
        if (sec.kind == gamedata::PanelBlockKind::GlobalsGroup &&
            gamedata::evaluatePanelVisibility(gd, sec.visible_if, globals)) {
            return true;
        }
    }
    return false;
}

bool FactoryNodeEditor::customPanelHasGlobalsSection(size_t panelIndex) const {
    if (!m_graph) return false;
    const auto& gd = m_graph->getGameData();
    if (panelIndex >= gd.panels.size()) return false;
    const auto& globals = m_graph->getResolvedGlobals();
    if (!gamedata::evaluatePanelVisibility(gd, gd.panels[panelIndex].visible_if, globals)) {
        return false;
    }
    for (const auto& sec : gd.panels[panelIndex].sections) {
        if (sec.kind == gamedata::PanelBlockKind::GlobalsGroup &&
            gamedata::evaluatePanelVisibility(gd, sec.visible_if, globals)) {
            return true;
        }
    }
    return false;
}

bool FactoryNodeEditor::isCustomPanelVisible(size_t panelIndex) const {
    if (!m_graph) return false;
    const auto& gd = m_graph->getGameData();
    if (panelIndex >= gd.panels.size()) return false;
    return gamedata::evaluatePanelVisibility(gd, gd.panels[panelIndex].visible_if, m_graph->getResolvedGlobals());
}

ProblemCounts FactoryNodeEditor::getProblemCounts() const {
    ensureProblemsCacheFresh();
    return m_cachedProblemCounts;
}

const std::vector<GraphProblem>& FactoryNodeEditor::getCachedProblems() const {
    ensureProblemsCacheFresh();
    return m_cachedProblems;
}

void FactoryNodeEditor::draw() {
    if (!m_context) return;

    m_isFocused = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);

    if (!isAutosaveSuspended() && std::chrono::steady_clock::now() > m_nextAutosaveTime && SettingsManager::instance().getSettings().autoSaveEnabled) {
        if (m_isDirty && !m_projectFilePath.empty()) {
            LOG(INFO) << "Auto-saved project: " << m_projectFilePath;
            save();
        }
        m_nextAutosaveTime = std::chrono::steady_clock::now() +
                           std::chrono::minutes(std::max(1, SettingsManager::instance().getSettings().autoSaveIntervalMinutes));
    }

    ed::SetCurrentEditor(m_context);

    // Ensure active subgraph still exists before starting the canvas frame (silent ancestor fallback)
    ensureActiveSubgraphValidAfterMutation();

    // If canvas already initialized on a prior frame and first-entry auto-fit is pending, apply before Begin()
    // so this frame renders already framed with zero single-frame flash.
    if (m_hasRenderedOnce && m_pendingAutoFitOnEntry) {
        applyPendingAutoFitOnEntry();
    }

    updateDebugInfo();

    ImVec2 avail = ImGui::GetContentRegionAvail();
    ImVec2 canvasSize(std::max(4.0f, avail.x), std::max(4.0f, avail.y));

    m_windowPos = ImGui::GetCursorScreenPos();
    m_windowSize = canvasSize;

    m_inEditorBeginEnd = true;
    ed::Begin(m_editorName.c_str(), canvasSize);

    // Ensure cached headless canvas view is current before quadtree / draw passes
    ensureCanvasViewFresh();
    if (m_quadtreeBuiltForViewCount != m_canvasViewRebuildCount) {
        m_quadtreeNeedsRebuild = true;
    }

    // Check if any visible canvas item (node, subgraph card, or portal) is outside current quadtree bounds
    if (!m_quadtreeNeedsRebuild && m_nodeQuadtree) {
        auto bounds = m_nodeQuadtree->getBox();
        const NodeDensity density = SettingsManager::instance().getSettings().nodeDensity;
        auto checkBox = [&](const ImVec2& pos, const ImVec2& sz) -> bool {
            if (!std::isfinite(pos.x) || !std::isfinite(pos.y) ||
                std::abs(pos.x) >= kMaxCanvasCoord || std::abs(pos.y) >= kMaxCanvasCoord) {
                return false;
            }
            quadtree::Box<float> itemBox(quadtree::Vector2<float>(pos.x, pos.y),
                                         quadtree::Vector2<float>(sz.x, sz.y));
            return bounds.contains(itemBox);
        };
        for (uint64_t nid : m_cachedCanvasView.direct_node_ids) {
            const Node* node = m_graph->getNode(nid);
            if (!node) continue;
            if (!checkBox(ImVec2(node->position.x, node->position.y), resolveNodeSizeForBounds(*node, *m_graph))) {
                m_quadtreeNeedsRebuild = true;
                break;
            }
        }
        if (!m_quadtreeNeedsRebuild) {
            for (const auto& card : m_cachedCanvasView.subgraph_cards) {
                const Subgraph* sg = m_graph->getSubgraph(card.subgraph_id);
                if (!sg) continue;
                const NodeLayout layout = computeSubgraphCardLayout(card, density);
                if (!checkBox(ImVec2(sg->position.x, sg->position.y), ImVec2(layout.size.x, layout.size.y))) {
                    m_quadtreeNeedsRebuild = true;
                    break;
                }
            }
        }
        if (!m_quadtreeNeedsRebuild) {
            for (const auto& portal : m_cachedCanvasView.portals) {
                const NodeLayout layout = computePortalCardLayout(portal, density);
                if (!checkBox(ImVec2(portal.position.x, portal.position.y), ImVec2(layout.size.x, layout.size.y))) {
                    m_quadtreeNeedsRebuild = true;
                    break;
                }
            }
        }
    }

    // Rebuild quadtree if needed
    if (m_quadtreeNeedsRebuild || !m_nodeQuadtree) {
        rebuildQuadtree();
        m_quadtreeNeedsRebuild = false;
    }

    drawNodes();
    drawConnections();
    drawAndHandleGeneratorStampOverlay();
    if (!isGeneratorStampActive()) {
        if (m_isFocused) {
            handleUserInteractions();
        }
        handleContextMenus();
    }
    handlePopups();

    syncSelectionCache();
    {
        // ed::GetCurrentZoom() returns InvScale (1.0f / ViewScale); convert to actual visual ViewScale
        // so m_lastZoom stays consistent with ed::GetViewState(), SubgraphCamera::zoom, and Status Bar %.
        const float invZoom = ed::GetCurrentZoom();
        if (std::isfinite(invZoom) && invZoom > 1e-6f) {
            m_lastZoom = 1.0f / invZoom;
        }
    }

    ed::End(); // End node editor
    m_inEditorBeginEnd = false;
    m_hasRenderedOnce = true;

    flushPendingGeneratorStampCommit();

    // Flush any scope navigation triggered inside Begin..End (double-click card/portal, context menu jumps)
    // and apply first-entry auto-fit now that m_Canvas is initialized and out of Begin..End.
    if (m_pendingNav.kind != PendingNavRequest::Kind::None) {
        flushPendingNavigation();
    }
    if (m_pendingAutoFitOnEntry) {
        applyPendingAutoFitOnEntry();
    }

    // Apply live drag updates and commit finished drags reported by DragAction
    // Supports direct Nodes, Subgraph Cards, and Boundary Portals with co-translation of
    // both same-subgraph Connection::waypoints and per-canvas CrossingWaypointData (§6.3).
    {
        bool dragFinished = false;
        int draggedCount = ed::QueryDraggedNodes(nullptr, 0, &dragFinished);
        if (draggedCount > 0) {
            std::vector<ed::DraggedNode> dragged(static_cast<size_t>(draggedCount));
            draggedCount = ed::QueryDraggedNodes(dragged.data(), draggedCount, &dragFinished);
            dragged.resize(static_cast<size_t>(std::max(0, draggedCount)));

            // Capture initial portal saved positions BEFORE applying any live portal position updates
            if (!m_nodeDragTrackingActive) {
                m_dragInitialPortalSavedPositions.clear();
                m_dragInitialPortalEffectivePositions.clear();
                const Subgraph* activeSg = (m_activeSubgraphId != kRootSubgraphId)
                    ? m_graph->getSubgraph(m_activeSubgraphId)
                    : nullptr;
                for (const auto& dn : dragged) {
                    if (IdUtils::classifyNodeId(dn.Id) != IdUtils::NodeIdKind::BoundaryPortal) continue;
                    const uint64_t peerPortId = IdUtils::fromPortalNodeId(dn.Id);
                    std::optional<Vec2> savedPos;
                    if (activeSg) {
                        if (auto it = activeSg->portal_positions.find(peerPortId);
                            it != activeSg->portal_positions.end()) {
                            savedPos = it->second;
                        }
                    }
                    m_dragInitialPortalSavedPositions[peerPortId] = savedPos;
                    if (const BoundaryPortalView* pv = findCachedPortalView(peerPortId)) {
                        m_dragInitialPortalEffectivePositions[peerPortId] = pv->position;
                    } else if (savedPos.has_value()) {
                        m_dragInitialPortalEffectivePositions[peerPortId] = *savedPos;
                    } else {
                        m_dragInitialPortalEffectivePositions[peerPortId] = Vec2{dn.StartPosition.x, dn.StartPosition.y};
                    }
                }
            }

            std::unordered_map<uint64_t, Vec2> draggedNodeDeltas;
            std::unordered_map<uint64_t, Vec2> draggedSubgraphDeltas;
            std::unordered_map<uint64_t, Vec2> draggedPortalDeltas;
            draggedNodeDeltas.reserve(dragged.size());

            bool anyPosChanged = false;
            for (const auto& dn : dragged) {
                const Vec2 startPos{dn.StartPosition.x, dn.StartPosition.y};
                const Vec2 newPos{dn.CurrentPosition.x, dn.CurrentPosition.y};
                if (!startPos.isFinite() || !newPos.isFinite()) continue;

                switch (IdUtils::classifyNodeId(dn.Id)) {
                    case IdUtils::NodeIdKind::RealNode: {
                        const uint64_t nid = IdUtils::fromNodeId(dn.Id);
                        if (Node* n = m_graph->getNode(nid)) {
                            draggedNodeDeltas[nid] = newPos - startPos;
                            if (n->position != newPos) {
                                m_graph->setNodePosition(nid, newPos);
                                anyPosChanged = true;
                            }
                        }
                        break;
                    }
                    case IdUtils::NodeIdKind::SubgraphCard: {
                        const uint64_t sgId = IdUtils::fromSubgraphNodeId(dn.Id);
                        if (Subgraph* sg = m_graph->getSubgraph(sgId)) {
                            draggedSubgraphDeltas[sgId] = newPos - startPos;
                            if (sg->position != newPos) {
                                m_graph->setSubgraphPosition(sgId, newPos);
                                anyPosChanged = true;
                            }
                        }
                        break;
                    }
                    case IdUtils::NodeIdKind::BoundaryPortal: {
                        if (m_activeSubgraphId != kRootSubgraphId) {
                            const uint64_t peerPortId = IdUtils::fromPortalNodeId(dn.Id);
                            const Vec2 effStart = m_dragInitialPortalEffectivePositions.contains(peerPortId)
                                ? m_dragInitialPortalEffectivePositions[peerPortId]
                                : startPos;
                            draggedPortalDeltas[peerPortId] = newPos - effStart;
                            const Subgraph* activeSg = m_graph->getSubgraph(m_activeSubgraphId);
                            bool changed = true;
                            if (activeSg) {
                                if (auto it = activeSg->portal_positions.find(peerPortId);
                                    it != activeSg->portal_positions.end() && it->second == newPos) {
                                    changed = false;
                                }
                            }
                            if (changed) {
                                m_graph->setSubgraphPortalPosition(m_activeSubgraphId, peerPortId, newPos);
                                anyPosChanged = true;
                            }
                        }
                        break;
                    }
                    case IdUtils::NodeIdKind::Unknown:
                        break;
                }
            }

            auto findVisualEndpointDelta = [&](const VisualEndpointKey& ep) -> std::optional<Vec2> {
                switch (ep.kind) {
                    case VisualEndpointKind::RealPort: {
                        const Port* p = m_graph->getPort(ep.id);
                        if (!p) return std::nullopt;
                        auto it = draggedNodeDeltas.find(p->node_id);
                        return (it != draggedNodeDeltas.end()) ? std::optional<Vec2>(it->second) : std::nullopt;
                    }
                    case VisualEndpointKind::SubgraphProxyPin: {
                        auto it = draggedSubgraphDeltas.find(ep.id);
                        return (it != draggedSubgraphDeltas.end()) ? std::optional<Vec2>(it->second) : std::nullopt;
                    }
                    case VisualEndpointKind::BoundaryPortal: {
                        auto it = draggedPortalDeltas.find(ep.id);
                        return (it != draggedPortalDeltas.end()) ? std::optional<Vec2>(it->second) : std::nullopt;
                    }
                }
                return std::nullopt;
            };

            // Capture initial waypoints on first frame of a drag for live co-translation
            if (!m_nodeDragTrackingActive) {
                m_dragInitialWaypoints.clear();
                for (const auto& conn : m_graph->getConnections()) {
                    if (conn.waypoints.empty()) continue;
                    const Port* fp = m_graph->getPort(conn.from_port);
                    const Port* tp = m_graph->getPort(conn.to_port);
                    if (fp && tp &&
                        draggedNodeDeltas.contains(fp->node_id) &&
                        draggedNodeDeltas.contains(tp->node_id)) {
                        m_dragInitialWaypoints.emplace(conn.id, conn.waypoints);
                    }
                }
                m_dragInitialCrossingWaypoints.clear();
                for (const auto& [key, data] : m_graph->getAllCrossingWaypoints()) {
                    if (key.canvas_subgraph_id != m_activeSubgraphId || data.waypoints.empty()) continue;
                    if (findVisualEndpointDelta(key.from).has_value() &&
                        findVisualEndpointDelta(key.to).has_value()) {
                        m_dragInitialCrossingWaypoints.emplace(key, data);
                    }
                }
                m_nodeDragTrackingActive = true;
            }

            // Live co-translation of same-subgraph waypoints whose both endpoint nodes are dragged together
            for (const auto& [connId, initialWps] : m_dragInitialWaypoints) {
                const Connection* conn = m_graph->getConnection(connId);
                if (!conn) continue;
                const Port* fp = m_graph->getPort(conn->from_port);
                const Port* tp = m_graph->getPort(conn->to_port);
                if (!fp || !tp) continue;
                auto fIt = draggedNodeDeltas.find(fp->node_id);
                auto tIt = draggedNodeDeltas.find(tp->node_id);
                if (fIt == draggedNodeDeltas.end() || tIt == draggedNodeDeltas.end()) continue;
                const Vec2 delta = (fIt->second + tIt->second) * 0.5f;
                if (!delta.isFinite()) continue;
                std::vector<Vec2> shifted;
                shifted.reserve(initialWps.size());
                for (const Vec2& wp : initialWps) {
                    shifted.push_back(wp + delta);
                }
                m_graph->setConnectionWaypoints(connId, std::move(shifted));
            }

            // Live co-translation of per-canvas crossing waypoints whose both visual endpoints are dragged together
            for (const auto& [key, initialData] : m_dragInitialCrossingWaypoints) {
                const auto dFrom = findVisualEndpointDelta(key.from);
                const auto dTo = findVisualEndpointDelta(key.to);
                if (!dFrom.has_value() || !dTo.has_value()) continue;
                const Vec2 delta = (*dFrom + *dTo) * 0.5f;
                if (!delta.isFinite()) continue;
                CrossingWaypointData shifted = initialData;
                for (Vec2& wp : shifted.waypoints) {
                    wp = wp + delta;
                }
                m_graph->setCrossingWaypoints(key, std::move(shifted));
            }

            if (anyPosChanged) {
                m_quadtreeNeedsRebuild = true;
                m_staggerDirty = true;
            }

            if (dragFinished) {
                std::vector<NodeMoveSpec> nodeMoves;
                std::vector<SubgraphMoveSpec> subgraphMoves;
                std::vector<PortalMoveSpec> portalMoves;
                for (const auto& dn : dragged) {
                    const Vec2 startPos{dn.StartPosition.x, dn.StartPosition.y};
                    const Vec2 finalPos{dn.CurrentPosition.x, dn.CurrentPosition.y};
                    if (!startPos.isFinite() || !finalPos.isFinite()) continue;

                    switch (IdUtils::classifyNodeId(dn.Id)) {
                        case IdUtils::NodeIdKind::RealNode: {
                            const uint64_t nid = IdUtils::fromNodeId(dn.Id);
                            if (m_graph->getNode(nid) && startPos != finalPos) {
                                nodeMoves.push_back(NodeMoveSpec{nid, startPos, finalPos});
                            }
                            break;
                        }
                        case IdUtils::NodeIdKind::SubgraphCard: {
                            const uint64_t sgId = IdUtils::fromSubgraphNodeId(dn.Id);
                            if (m_graph->getSubgraph(sgId) && startPos != finalPos) {
                                subgraphMoves.push_back(SubgraphMoveSpec{sgId, startPos, finalPos});
                            }
                            break;
                        }
                        case IdUtils::NodeIdKind::BoundaryPortal: {
                            if (m_activeSubgraphId != kRootSubgraphId) {
                                const uint64_t peerPortId = IdUtils::fromPortalNodeId(dn.Id);
                                const std::optional<Vec2> oldSaved =
                                    m_dragInitialPortalSavedPositions.contains(peerPortId)
                                        ? m_dragInitialPortalSavedPositions[peerPortId]
                                        : std::nullopt;
                                const Vec2 oldEff =
                                    m_dragInitialPortalEffectivePositions.contains(peerPortId)
                                        ? m_dragInitialPortalEffectivePositions[peerPortId]
                                        : startPos;
                                if (oldEff != finalPos) {
                                    portalMoves.push_back(PortalMoveSpec{peerPortId, oldSaved, oldEff, finalPos});
                                } else if (!oldSaved.has_value()) {
                                    // Clicked without dragging an auto-placed portal: clear transient saved pos
                                    m_graph->eraseSubgraphPortalPosition(m_activeSubgraphId, peerPortId);
                                }
                            }
                            break;
                        }
                        case IdUtils::NodeIdKind::Unknown:
                            break;
                    }
                }
                if (auto cmd = buildMoveCanvasItemsWithWaypointsCommand(
                        *m_graph, m_activeSubgraphId,
                        nodeMoves, subgraphMoves, portalMoves,
                        &m_dragInitialWaypoints, &m_dragInitialCrossingWaypoints)) {
                    executeCommand(std::move(cmd));
                }
                m_dragInitialWaypoints.clear();
                m_dragInitialCrossingWaypoints.clear();
                m_dragInitialPortalSavedPositions.clear();
                m_dragInitialPortalEffectivePositions.clear();
                m_nodeDragTrackingActive = false;
                m_staggerDirty = true;
            }
        } else if (m_nodeDragTrackingActive) {
            for (const auto& [connId, initialWps] : m_dragInitialWaypoints) {
                m_graph->setConnectionWaypoints(connId, initialWps);
            }
            for (const auto& [key, initialData] : m_dragInitialCrossingWaypoints) {
                m_graph->setCrossingWaypoints(key, initialData);
            }
            if (m_activeSubgraphId != kRootSubgraphId) {
                for (const auto& [peerPortId, oldSaved] : m_dragInitialPortalSavedPositions) {
                    if (oldSaved.has_value()) {
                        m_graph->setSubgraphPortalPosition(m_activeSubgraphId, peerPortId, *oldSaved);
                    } else {
                        m_graph->eraseSubgraphPortalPosition(m_activeSubgraphId, peerPortId);
                    }
                }
            }
            m_dragInitialWaypoints.clear();
            m_dragInitialCrossingWaypoints.clear();
            m_dragInitialPortalSavedPositions.clear();
            m_dragInitialPortalEffectivePositions.clear();
            m_nodeDragTrackingActive = false;
        }
    }

    // Apply live & finished waypoint drags reported by DragAction (including drag-on-label to create waypoint)
    // Handles both RealLink (Connection::waypoints) and VisualLink (per-canvas CrossingWaypointData).
    {
        auto rollbackLiveCrossingDrag = [&]() {
            if (!m_liveCrossingWaypointDrag.has_value()) return;
            if (m_liveCrossingWaypointDrag->initialData.has_value()) {
                m_graph->setCrossingWaypoints(m_liveCrossingWaypointDrag->key, *m_liveCrossingWaypointDrag->initialData);
            } else {
                m_graph->clearCrossingWaypoints(m_liveCrossingWaypointDrag->key);
            }
            m_liveCrossingWaypointDrag.reset();
        };

        ed::DraggedWaypoint draggedWp;
        bool wpDragFinished = false;
        if (ed::QueryDraggedWaypoint(&draggedWp, &wpDragFinished) && draggedWp.Index >= 0) {
            const size_t wpIdx = static_cast<size_t>(draggedWp.Index);
            const Vec2 startPos{draggedWp.StartPosition.x, draggedWp.StartPosition.y};
            const Vec2 curPos{draggedWp.CurrentPosition.x, draggedWp.CurrentPosition.y};

            if (IdUtils::classifyLinkId(draggedWp.Link) == IdUtils::LinkIdKind::RealLink) {
                rollbackLiveCrossingDrag();
                const uint64_t connId = IdUtils::fromLinkId(draggedWp.Link);
                if (draggedWp.IsNew) {
                    if (curPos.isFinite()) {
                        if (!wpDragFinished) {
                            if (!m_liveCreatedWaypoint.has_value()) {
                                m_graph->insertConnectionWaypoint(connId, wpIdx, curPos, /*as_label_waypoint=*/true);
                                m_liveCreatedWaypoint = std::make_pair(connId, wpIdx);
                            } else if (m_liveCreatedWaypoint->first == connId) {
                                m_graph->moveConnectionWaypoint(connId, m_liveCreatedWaypoint->second, curPos);
                            }
                        } else {
                            size_t commitIdx = wpIdx;
                            if (m_liveCreatedWaypoint.has_value()) {
                                if (m_liveCreatedWaypoint->first == connId) {
                                    commitIdx = m_liveCreatedWaypoint->second;
                                }
                                m_graph->removeConnectionWaypoint(
                                    m_liveCreatedWaypoint->first, m_liveCreatedWaypoint->second);
                                m_liveCreatedWaypoint.reset();
                            }
                            if (!startPos.isFinite() || startPos != curPos) {
                                executeCommand(std::make_unique<AddWaypointCommand>(
                                    connId, commitIdx, curPos, /*asLabelWaypoint=*/true));
                                m_pendingSelectWaypoint = std::make_pair(draggedWp.Link, static_cast<int>(commitIdx));
                            }
                        }
                    } else if (wpDragFinished && m_liveCreatedWaypoint.has_value()) {
                        m_graph->removeConnectionWaypoint(
                            m_liveCreatedWaypoint->first, m_liveCreatedWaypoint->second);
                        m_liveCreatedWaypoint.reset();
                    }
                } else if (curPos.isFinite()) {
                    m_graph->moveConnectionWaypoint(connId, wpIdx, curPos);
                    if (wpDragFinished && startPos.isFinite() && startPos != curPos) {
                        executeCommand(std::make_unique<MoveWaypointCommand>(connId, wpIdx, startPos, curPos));
                    }
                }
            } else if (IdUtils::classifyLinkId(draggedWp.Link) == IdUtils::LinkIdKind::VisualLink) {
                if (m_liveCreatedWaypoint.has_value()) {
                    m_graph->removeConnectionWaypoint(m_liveCreatedWaypoint->first, m_liveCreatedWaypoint->second);
                    m_liveCreatedWaypoint.reset();
                }
                const uint64_t internId = IdUtils::fromVisualLinkId(draggedWp.Link);
                if (const CrossingWaypointKey* keyPtr = m_subgraphHandles.findVisualLink(internId)) {
                    const CrossingWaypointKey key = *keyPtr;
                    if (!m_liveCrossingWaypointDrag.has_value() || !(m_liveCrossingWaypointDrag->key == key)) {
                        rollbackLiveCrossingDrag();
                        std::optional<CrossingWaypointData> initial;
                        if (const CrossingWaypointData* existing = m_graph->getCrossingWaypoints(key)) {
                            initial = *existing;
                        }
                        m_liveCrossingWaypointDrag = LiveCrossingWaypointDrag{
                            key, std::move(initial), wpIdx, draggedWp.IsNew
                        };
                    }

                    auto& dragState = *m_liveCrossingWaypointDrag;
                    if (curPos.isFinite()) {
                        if (!wpDragFinished) {
                            if (dragState.isNew) {
                                CrossingWaypointData preview = insertCrossingWaypointData(
                                    dragState.initialData, dragState.activeIndex, curPos, /*asLabelWaypoint=*/true);
                                m_graph->setCrossingWaypoints(key, std::move(preview));
                            } else if (auto preview = moveCrossingWaypointData(
                                           dragState.initialData, dragState.activeIndex, curPos)) {
                                m_graph->setCrossingWaypoints(key, std::move(*preview));
                            }
                        } else {
                            const std::optional<CrossingWaypointData> oldData = dragState.initialData;
                            const size_t commitIdx = dragState.activeIndex;
                            const bool wasNew = dragState.isNew;
                            rollbackLiveCrossingDrag();

                            if (!startPos.isFinite() || startPos != curPos) {
                                std::optional<CrossingWaypointData> newData;
                                if (wasNew) {
                                    newData = insertCrossingWaypointData(oldData, commitIdx, curPos, /*asLabelWaypoint=*/true);
                                } else {
                                    newData = moveCrossingWaypointData(oldData, commitIdx, curPos);
                                }
                                if (newData.has_value()) {
                                    executeCommand(std::make_unique<SetCrossingWaypointsCommand>(key, oldData, newData));
                                    if (wasNew) {
                                        m_pendingSelectWaypoint = std::make_pair(draggedWp.Link, static_cast<int>(commitIdx));
                                    }
                                }
                            }
                        }
                    } else if (wpDragFinished) {
                        rollbackLiveCrossingDrag();
                    }
                }
            }
        } else {
            if (m_liveCreatedWaypoint.has_value()) {
                // Live label-create drag aborted without dragFinished: roll back preview waypoint
                m_graph->removeConnectionWaypoint(
                    m_liveCreatedWaypoint->first, m_liveCreatedWaypoint->second);
                m_liveCreatedWaypoint.reset();
            }
            rollbackLiveCrossingDrag();
        }
    }

    // Handle Delete key on a selected waypoint handle (RealLink & VisualLink)
    {
        ed::LinkId deletedWpLink = ed::LinkId::Invalid;
        int deletedWpIdx = -1;
        if (ed::QueryDeletedWaypoint(&deletedWpLink, &deletedWpIdx) && deletedWpIdx >= 0) {
            const size_t idx = static_cast<size_t>(deletedWpIdx);
            if (IdUtils::classifyLinkId(deletedWpLink) == IdUtils::LinkIdKind::RealLink) {
                const uint64_t connId = IdUtils::fromLinkId(deletedWpLink);
                if (const Connection* conn = m_graph->getConnection(connId)) {
                    if (idx < conn->waypoints.size()) {
                        executeCommand(std::make_unique<RemoveWaypointCommand>(connId, idx, conn->waypoints[idx]));
                    }
                }
            } else if (IdUtils::classifyLinkId(deletedWpLink) == IdUtils::LinkIdKind::VisualLink) {
                if (const CrossingWaypointKey* key = m_subgraphHandles.findVisualLink(IdUtils::fromVisualLinkId(deletedWpLink))) {
                    if (const CrossingWaypointData* existing = m_graph->getCrossingWaypoints(*key);
                        existing && idx < existing->waypoints.size()) {
                        const std::optional<CrossingWaypointData> oldData = *existing;
                        const std::optional<CrossingWaypointData> newData = removeCrossingWaypointData(oldData, idx);
                        executeCommand(std::make_unique<SetCrossingWaypointsCommand>(*key, oldData, newData));
                    }
                }
            }
        }
    }

    // Handle double-click on waypoint (delete) or link segment (insert waypoint) for RealLink & VisualLink
    if (m_isFocused && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        ed::LinkId dblWpLink = ed::LinkId::Invalid;
        int dblWpIdx = -1;
        if (ed::GetDoubleClickedWaypoint(&dblWpLink, &dblWpIdx) && dblWpIdx >= 0) {
            const size_t idx = static_cast<size_t>(dblWpIdx);
            if (IdUtils::classifyLinkId(dblWpLink) == IdUtils::LinkIdKind::RealLink) {
                const uint64_t connId = IdUtils::fromLinkId(dblWpLink);
                if (const Connection* conn = m_graph->getConnection(connId)) {
                    if (idx < conn->waypoints.size()) {
                        executeCommand(std::make_unique<RemoveWaypointCommand>(connId, idx, conn->waypoints[idx]));
                        ed::ClearSelectedWaypoint();
                    }
                }
            } else if (IdUtils::classifyLinkId(dblWpLink) == IdUtils::LinkIdKind::VisualLink) {
                if (const CrossingWaypointKey* key = m_subgraphHandles.findVisualLink(IdUtils::fromVisualLinkId(dblWpLink))) {
                    if (const CrossingWaypointData* existing = m_graph->getCrossingWaypoints(*key);
                        existing && idx < existing->waypoints.size()) {
                        const std::optional<CrossingWaypointData> oldData = *existing;
                        const std::optional<CrossingWaypointData> newData = removeCrossingWaypointData(oldData, idx);
                        executeCommand(std::make_unique<SetCrossingWaypointsCommand>(*key, oldData, newData));
                        ed::ClearSelectedWaypoint();
                    }
                }
            }
        } else {
            ed::LinkId dblLink = ed::LinkId::Invalid;
            ImVec2 dblPos(0.0f, 0.0f);
            int insertIdx = -1;
            if (ed::GetDoubleClickedLinkInfo(&dblLink, &dblPos, &insertIdx)) {
                const Vec2 wpPos{dblPos.x, dblPos.y};
                if (wpPos.isFinite()) {
                    if (IdUtils::classifyLinkId(dblLink) == IdUtils::LinkIdKind::RealLink) {
                        const uint64_t connId = IdUtils::fromLinkId(dblLink);
                        if (const Connection* conn = m_graph->getConnection(connId)) {
                            const size_t clampedIdx = (insertIdx >= 0)
                                ? std::min(static_cast<size_t>(insertIdx), conn->waypoints.size())
                                : conn->waypoints.size();
                            executeCommand(std::make_unique<AddWaypointCommand>(connId, clampedIdx, wpPos));
                            m_pendingSelectWaypoint = std::make_pair(dblLink, static_cast<int>(clampedIdx));
                        }
                    } else if (IdUtils::classifyLinkId(dblLink) == IdUtils::LinkIdKind::VisualLink) {
                        if (const CrossingWaypointKey* key = m_subgraphHandles.findVisualLink(IdUtils::fromVisualLinkId(dblLink))) {
                            std::optional<CrossingWaypointData> oldData;
                            if (const CrossingWaypointData* existing = m_graph->getCrossingWaypoints(*key)) {
                                oldData = *existing;
                            }
                            const size_t curCount = oldData.has_value() ? oldData->waypoints.size() : 0;
                            const size_t clampedIdx = (insertIdx >= 0)
                                ? std::min(static_cast<size_t>(insertIdx), curCount)
                                : curCount;
                            const CrossingWaypointData newData = insertCrossingWaypointData(
                                oldData, clampedIdx, wpPos, /*asLabelWaypoint=*/false);
                            executeCommand(std::make_unique<SetCrossingWaypointsCommand>(*key, oldData, newData));
                            m_pendingSelectWaypoint = std::make_pair(dblLink, static_cast<int>(clampedIdx));
                        }
                    }
                }
            }
        }
    }

    // Show link hover tooltip (always visible on hover, even when zoomed out or wire is short)
    if (!m_recipePickerOpen &&
        !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel)) {
        ed::LinkId hoveredLink = ed::GetHoveredLink();
        if (hoveredLink != ed::LinkId::Invalid) {
            ed::LinkId hoveredWpLink = ed::LinkId::Invalid;
            int hoveredWpIdx = -1;
            const bool hoveringWp = ed::GetHoveredWaypoint(&hoveredWpLink, &hoveredWpIdx);
            ed::LinkId hoveredLblLink = ed::LinkId::Invalid;
            const bool hoveringLabel = ed::GetHoveredLinkLabel(&hoveredLblLink);
            std::string tip;
            if (IdUtils::classifyLinkId(hoveredLink) == IdUtils::LinkIdKind::RealLink) {
                if (const Connection* conn = m_graph->getConnection(IdUtils::fromLinkId(hoveredLink))) {
                    tip = buildLinkTooltipText(*conn, hoveringWp, hoveringLabel);
                }
            } else if (IdUtils::classifyLinkId(hoveredLink) == IdUtils::LinkIdKind::VisualLink) {
                if (const CrossingWaypointKey* key = m_subgraphHandles.findVisualLink(IdUtils::fromVisualLinkId(hoveredLink))) {
                    if (const VisualLinkView* vl = findCachedVisualLinkView(*key)) {
                        tip = buildVisualLinkTooltipText(*vl, hoveringWp, hoveringLabel);
                    }
                }
            }
            if (!tip.empty()) {
                const theme::ThemePalette& pal = theme::getActiveThemePalette();
                ImGui::PushStyleColor(ImGuiCol_PopupBg, pal.panelBg);
                ImGui::PushStyleColor(ImGuiCol_Text, pal.textPrimary);
                ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, pal.popupRounding);
                ImGui::BeginTooltip();
                ImGui::TextUnformatted(tip.c_str());
                ImGui::EndTooltip();
                ImGui::PopStyleVar();
                ImGui::PopStyleColor(2);
            }
        }
    }

    ed::SetCurrentEditor(nullptr);
}

std::filesystem::path FactoryNodeEditor::previewPendingBackupPath() const {
    if (m_projectFilePath.empty()) return {};
    return ProjectMigrator::buildBackupPath(m_projectFilePath, m_pendingMigrationBackupVersion);
}

bool FactoryNodeEditor::save() {
    commitPendingEdits();
    if (!m_loadedSuccessfully || m_projectFilePath.empty()) {
        LOG(WARNING) << "Save refused: editor was not loaded successfully or path is empty: " << m_projectFilePath;
        return false;
    }

    std::filesystem::path createdBackupPath;
    if (m_pendingMigrationBackup) {
        std::error_code existsEc;
        if (std::filesystem::exists(m_projectFilePath, existsEc) && !existsEc) {
            const std::filesystem::path backupPath = previewPendingBackupPath();
            std::error_code copyEc;
            std::filesystem::copy_file(
                m_projectFilePath, backupPath,
                std::filesystem::copy_options::overwrite_existing, copyEc);
            if (copyEc) {
                LOG(ERROR) << "Failed to create pre-migration backup '" << backupPath
                           << "': " << copyEc.message();
                NotificationManager::instance().addNotification(
                    "Backup Failed",
                    "Could not create pre-migration backup '" + backupPath.filename().string() +
                        "': " + copyEc.message() + ". Save aborted to protect the original file.",
                    NotificationType::Error);
                return false;
            }
            createdBackupPath = backupPath;
            LOG(INFO) << "Created pre-migration backup: " << backupPath;
        }
    }

    syncActiveCameraToState();
    const SubgraphCamera* rootCam = m_rootCamera.initialized ? &m_rootCamera : nullptr;
    if (ProjectIO::saveProject(m_projectFilePath, *m_graph, this->m_context, rootCam)) {
        m_isDirty = false;
        m_migrationAutosaveSuspended = false;
        m_pendingMigrationBackup = false;
        m_pendingMigrationBackupVersion.clear();
        m_nextAutosaveTime = std::chrono::steady_clock::now() +
            std::chrono::minutes(std::max(1, SettingsManager::instance().getSettings().autoSaveIntervalMinutes));
        if (!createdBackupPath.empty()) {
            NotificationManager::instance().addToast(
                "Backup Created",
                "Saved backup of pre-migration project to " + createdBackupPath.filename().string(),
                NotificationType::Info,
                4.0f);
        }
        return true;
    }
    return false;
}

bool FactoryNodeEditor::saveAs(const std::filesystem::path &newFilePath, SaveAsMode mode) {
    if (newFilePath.empty()) {
        LOG(ERROR) << "SaveAs failed: path is empty";
        return false;
    }
    std::filesystem::path resolvedPath = ensureProjectExtension(newFilePath);
    if (!m_loadedSuccessfully && resolvedPath == m_projectFilePath) {
        LOG(WARNING) << "SaveAs refused: cannot overwrite corrupted project file: " << resolvedPath;
        return false;
    }

    bool overwritingCurrent = false;
    if (!m_projectFilePath.empty()) {
        std::error_code ec1, ec2;
        const auto curCanon = std::filesystem::weakly_canonical(m_projectFilePath, ec1);
        const auto tgtCanon = std::filesystem::weakly_canonical(resolvedPath, ec2);
        overwritingCurrent = (!ec1 && !ec2 && curCanon == tgtCanon) || (resolvedPath == m_projectFilePath);
    }

    std::filesystem::path createdBackupPath;
    if (m_pendingMigrationBackup && overwritingCurrent) {
        std::error_code existsEc;
        if (std::filesystem::exists(m_projectFilePath, existsEc) && !existsEc) {
            const std::filesystem::path backupPath = previewPendingBackupPath();
            std::error_code copyEc;
            std::filesystem::copy_file(
                m_projectFilePath, backupPath,
                std::filesystem::copy_options::overwrite_existing, copyEc);
            if (copyEc) {
                LOG(ERROR) << "Failed to create pre-migration backup '" << backupPath
                           << "': " << copyEc.message();
                NotificationManager::instance().addNotification(
                    "Backup Failed",
                    "Could not create pre-migration backup '" + backupPath.filename().string() +
                        "': " + copyEc.message() + ". Save aborted to protect the original file.",
                    NotificationType::Error);
                return false;
            }
            createdBackupPath = backupPath;
            LOG(INFO) << "Created pre-migration backup: " << backupPath;
        }
    }

    commitPendingEdits();
    syncActiveCameraToState();
    const SubgraphCamera* rootCam = m_rootCamera.initialized ? &m_rootCamera : nullptr;
    if (ProjectIO::saveProject(resolvedPath, *m_graph, this->m_context, rootCam)) {
        if (mode == SaveAsMode::SwitchToNewFile) {
            m_projectFilePath = resolvedPath;
            m_editorName = resolvedPath.stem().string();
            m_isDirty = false;
            m_loadedSuccessfully = true;
            m_migrationAutosaveSuspended = false;
            m_pendingMigrationBackup = false;
            m_pendingMigrationBackupVersion.clear();
            m_nextAutosaveTime = std::chrono::steady_clock::now() +
                std::chrono::minutes(std::max(1, SettingsManager::instance().getSettings().autoSaveIntervalMinutes));
        } else if (overwritingCurrent) {
            m_migrationAutosaveSuspended = false;
            m_pendingMigrationBackup = false;
            m_pendingMigrationBackupVersion.clear();
        }
        if (!createdBackupPath.empty()) {
            NotificationManager::instance().addToast(
                "Backup Created",
                "Saved backup of pre-migration project to " + createdBackupPath.filename().string(),
                NotificationType::Info,
                4.0f);
        }
        LOG(INFO) << "Project saved as: " << resolvedPath;
        return true;
    }
    LOG(ERROR) << "Failed to save project as: " << resolvedPath;
    return false;
}

bool FactoryNodeEditor::applyMigration(MigrationResult&& result,
                                       bool createBackupBeforeFirstSave,
                                       std::shared_ptr<const LoadedPack> targetPack) {
    if (!result.ok || !result.migrated_graph) {
        LOG(ERROR) << "applyMigration called with invalid MigrationResult: " << result.error;
        return false;
    }

    commitPendingEdits();
    syncActiveCameraToState();

    const std::string oldVersion = m_graph ? m_graph->getGameData().game.data_version : std::string{};

    // Clear undo/redo stack (Decision M4)
    m_undoRedoManager.clear();

    // Clear transient editor interaction, selection, and popup state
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
    m_recipePickerReplaceNodeId.reset();
    m_openReplaceRecipePickerDeferred = false;
    m_recipePickerOpen = false;
    m_selectedPortId = static_cast<uint64_t>(-1);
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

    // Swap in migrated graph
    m_graph = std::move(result.migrated_graph);

    // Keep active subgraph scope if still valid, else fall back to Root
    if (m_activeSubgraphId != kRootSubgraphId && m_graph->getSubgraph(m_activeSubgraphId) == nullptr) {
        m_activeSubgraphId = kRootSubgraphId;
        m_graph->setActiveSubgraphId(kRootSubgraphId);
        m_navHistory.reset(kRootSubgraphId);
    }
    refreshAncestorFallbackChain();

    // Refresh pack-dependent subsystems (icons, totals, custom panels, recipe search index)
    m_iconPackageId = IconCache::instance().registerPackage(m_graph->getGameData());
    m_resolvedTotalsSectionDefs = resolveTotalsSections(m_graph->getGameData());
    m_customPanelCaches.assign(m_graph->getGameData().panels.size(), CachedScopedPanel{});

    m_recipePicker.activeTabIndex = -1;
    m_recipePicker.enumFilters.clear();
    m_recipePicker.tristateFilters.clear();
    m_recipePicker.rangeFilters.clear();
    m_recipePicker.rangeTextBufs.clear();
    m_recipePicker.sortKind = gamedata::RecipePickerSortKind::Relevance;
    m_recipePicker.customSortIndex = -1;
    m_recipePicker.sortDescending = false;
    m_recipeSearchState.reset();
    if (targetPack && targetPack->recipe_search_index) {
        m_loadedPack = std::move(targetPack);
        m_recipeSearchIndex = m_loadedPack->recipe_search_index;
    } else {
        m_loadedPack.reset();
        m_recipeSearchIndex = std::make_shared<const gamedata::RecipeSearchIndex>(
            gamedata::RecipeSearchIndex::build(m_graph->getGameData()));
    }

    // Invalidate all generation caches
    m_canvasViewValid = false;
    m_nodeRenderCacheValid = false;
    m_nodeRenderCache.clear();
    m_quadtreeNeedsRebuild = true;
    m_staggerDirty = true;
    m_connectionBoundsDirty = true;
    m_problemsCacheTopologyGen = 0;
    m_problemsCacheSolveGen = 0;
    m_explorerCacheTopologyGen = 0;
    m_explorerCacheSolveGen = 0;
    m_sharedCacheTopologyGen = 0;
    m_sharedCacheSolveGen = 0;
    m_expandedSelCountTopoGen = 0;
    m_expandedSelCountSelGen = 0;
    m_subgraphInnerBulkTopoGen = 0;
    m_subgraphInnerBulkSolveGen = 0;
    m_totalsCache.valid = false;
    m_groupTooltipCache.valid = false;
    resetGeneratorStateForNewPack();
    ++m_scopeGen;

    rebuildQuadtree();
    runSolve(/*updateDebugTiming=*/true);

    // File safety: mark dirty, suspend autosave until first explicit save, and arm backup if requested (M3)
    m_isDirty = true;
    m_migrationAutosaveSuspended = true;
    if (createBackupBeforeFirstSave && !m_projectFilePath.empty()) {
        std::error_code ec;
        if (std::filesystem::exists(m_projectFilePath, ec) && !ec) {
            if (!m_pendingMigrationBackup) {
                // Preserve the very first pre-migration version if the user migrates twice before saving.
                m_pendingMigrationBackupVersion = oldVersion;
            }
            m_pendingMigrationBackup = true;
        }
    }

    LOG(INFO) << "Applied pack migration to project '" << m_editorName << "' -> "
              << m_graph->getGameData().game.id << " (" << m_graph->getGameData().game.data_version << ")";
    return true;
}


void FactoryNodeEditor::undo() {
    commitPendingEdits();
    m_isContextMenuInitialized = false;
    m_isMachineConstraintPopoverInitialized = false;
    m_pinMathSession.clear();
    m_machineMathSession.clear();
    m_inspectorMachineMathSession.clear();
    m_paramMathSession.clear();
    m_bulkParamMathSession.clear();
    if (!m_undoRedoManager.canUndo()) return;

    const Command *command = m_undoRedoManager.getCommandToUndo();
    if (!command) return;

    CommandFlags flags = command->getFlags();

    m_undoRedoManager.undo(*m_graph);
    m_isDirty = true;
    ensureActiveSubgraphValidAfterMutation();
    pruneDeletedSelectionIds();
    VLOG(1) << "Undo command '" << command->getDescription() << "' executed in editor: " << m_editorName;

    if (flags.needsSolve) {
        runSolve(/*updateDebugTiming=*/true);
    }
    m_quadtreeNeedsRebuild |= flags.needsRebuild;
}

void FactoryNodeEditor::redo() {
    commitPendingEdits();
    m_isContextMenuInitialized = false;
    m_isMachineConstraintPopoverInitialized = false;
    m_pinMathSession.clear();
    m_machineMathSession.clear();
    m_inspectorMachineMathSession.clear();
    m_paramMathSession.clear();
    m_bulkParamMathSession.clear();
    if (!m_undoRedoManager.canRedo()) return;

    const Command *command = m_undoRedoManager.getCommandToRedo();
    if (!command) return;

    CommandFlags flags = command->getFlags();

    m_undoRedoManager.redo(*m_graph);
    m_isDirty = true;
    ensureActiveSubgraphValidAfterMutation();
    pruneDeletedSelectionIds();
    VLOG(1) << "Redo command '" << command->getDescription() << "' executed in editor: " << m_editorName;

    if (flags.needsSolve) {
        runSolve(/*updateDebugTiming=*/true);
    }
    m_quadtreeNeedsRebuild |= flags.needsRebuild;
}


void FactoryNodeEditor::executeCommand(std::unique_ptr<Command> command) {
    if (!command) return;
    commitActiveParamEdit();
    // check if it is a composite command and if it has no sub-commands, then ignore it
    if (auto compositeCommand = dynamic_cast<CompositeCommand*>(command.get())) {
        if (compositeCommand->isEmpty()) {
            return;
        }
    }
    CommandFlags flags = command->getFlags();
    m_undoRedoManager.executeCommand(std::move(command), *m_graph);
    m_isDirty = true;
    ensureActiveSubgraphValidAfterMutation();
    pruneDeletedSelectionIds();
    if (flags.needsSolve) {
        runSolve(/*updateDebugTiming=*/true);
    }
    m_quadtreeNeedsRebuild |= flags.needsRebuild;
}

void FactoryNodeEditor::updateDebugInfo() {
    m_debugInfo.filePath = m_projectFilePath;
    m_debugInfo.gameDataPath = m_graph->getGameData().manifest_path;
    m_debugInfo.totalNodes = static_cast<int>(m_graph->getNodes().size());
    m_debugInfo.totalConnections = static_cast<int>(m_graph->getConnections().size());
    m_debugInfo.totalPorts = static_cast<int>(m_graph->getPorts().size());
    m_debugInfo.selectionSize = ed::GetSelectedObjectCount();
    if (m_nodeQuadtree) {
        auto bounds = m_nodeQuadtree->getBox();
        m_debugInfo.quadtreeBoundsMin[0] = bounds.getTopLeft().x;
        m_debugInfo.quadtreeBoundsMin[1] = bounds.getTopLeft().y;
        m_debugInfo.quadtreeBoundsMax[0] = bounds.getTopLeft().x + bounds.getSize().x;
        m_debugInfo.quadtreeBoundsMax[1] = bounds.getTopLeft().y + bounds.getSize().y;

        ImVec2 canvasMin = ed::ScreenToCanvas(m_windowPos);
        ImVec2 canvasMax = ed::ScreenToCanvas(m_windowPos + m_windowSize);

        m_debugInfo.viewBoundsMin[0] = canvasMin.x;
        m_debugInfo.viewBoundsMin[1] = canvasMin.y;
        m_debugInfo.viewBoundsMax[0] = canvasMax.x;
        m_debugInfo.viewBoundsMax[1] = canvasMax.y;
    }

    m_debugInfo.undoStackSize = m_undoRedoManager.getUndoStackSize();
    m_debugInfo.redoStackSize = m_undoRedoManager.getRedoStackSize();
}

void FactoryNodeEditor::rebuildQuadtree() {
    ensureCanvasViewFresh();
    m_staggerDirty = true;
    m_connectionBoundsDirty = true;
    float maxAbsCoord = 0.0f;
    const NodeDensity density = SettingsManager::instance().getSettings().nodeDensity;

    std::vector<NodeQuadtreeData> items;
    items.reserve(m_cachedCanvasView.direct_node_ids.size() +
                  m_cachedCanvasView.subgraph_cards.size() +
                  m_cachedCanvasView.portals.size());

    auto trackMaxCoord = [&](const ImVec2& pos, const ImVec2& sz) {
        maxAbsCoord = std::max({maxAbsCoord,
                                std::abs(pos.x),
                                std::abs(pos.y),
                                std::abs(pos.x + sz.x),
                                std::abs(pos.y + sz.y)});
    };

    // 1. Direct nodes on active canvas
    for (uint64_t nid : m_cachedCanvasView.direct_node_ids) {
        Node* node = m_graph->getNode(nid);
        if (!node) continue;
        ImVec2 nodePos(node->position.x, node->position.y);
        if (!std::isfinite(nodePos.x) || !std::isfinite(nodePos.y) ||
            std::abs(nodePos.x) >= kMaxCanvasCoord || std::abs(nodePos.y) >= kMaxCanvasCoord) {
            nodePos = ImVec2(0.0f, 0.0f);
            m_graph->setNodePosition(node->id, Vec2{0.0f, 0.0f});
        }
        const ImVec2 nodeSize = resolveNodeSizeForBounds(*node, *m_graph);
        if (!std::isfinite(node->size.x) || !std::isfinite(node->size.y) ||
            node->size.x <= 0.0f || node->size.y <= 0.0f) {
            node->size = Vec2{nodeSize.x, nodeSize.y};
        }
        trackMaxCoord(nodePos, nodeSize);
        items.emplace_back(node->id, nodePos, nodeSize, IdUtils::NodeIdKind::RealNode);
    }

    // 2. Direct child Subgraph Cards on active canvas
    for (const auto& card : m_cachedCanvasView.subgraph_cards) {
        Subgraph* sg = m_graph->getSubgraph(card.subgraph_id);
        if (!sg) continue;
        ImVec2 sgPos(sg->position.x, sg->position.y);
        if (!std::isfinite(sgPos.x) || !std::isfinite(sgPos.y) ||
            std::abs(sgPos.x) >= kMaxCanvasCoord || std::abs(sgPos.y) >= kMaxCanvasCoord) {
            sgPos = ImVec2(0.0f, 0.0f);
            m_graph->setSubgraphPosition(sg->id, Vec2{0.0f, 0.0f});
        }
        const NodeLayout layout = computeSubgraphCardLayout(card, density);
        const ImVec2 sgSize(std::max(1.0f, layout.size.x), std::max(1.0f, layout.size.y));
        sg->size = Vec2{sgSize.x, sgSize.y};
        trackMaxCoord(sgPos, sgSize);
        items.emplace_back(sg->id, sgPos, sgSize, IdUtils::NodeIdKind::SubgraphCard);
    }

    // 3. Boundary Portal Cards on active canvas
    for (const auto& portal : m_cachedCanvasView.portals) {
        ImVec2 pPos(portal.position.x, portal.position.y);
        if (!std::isfinite(pPos.x) || !std::isfinite(pPos.y) ||
            std::abs(pPos.x) >= kMaxCanvasCoord || std::abs(pPos.y) >= kMaxCanvasCoord) {
            pPos = ImVec2(0.0f, 0.0f);
        }
        const NodeLayout layout = computePortalCardLayout(portal, density);
        const ImVec2 pSize(std::max(1.0f, layout.size.x), std::max(1.0f, layout.size.y));
        trackMaxCoord(pPos, pSize);
        items.emplace_back(portal.peer_port_id, pPos, pSize, IdUtils::NodeIdKind::BoundaryPortal);
    }

    const float margin = 2048.0f;
    float halfWorldSize = 131072.0f; // 2^17 minimum half-size (minimum 262,144 units total)
    while (halfWorldSize <= maxAbsCoord + margin && halfWorldSize < (1.0f * (1ULL << 30))) {
        halfWorldSize *= 2.0f;
    }
    float worldSize = halfWorldSize * 2.0f;

    quadtree::Box<float> worldBounds(
        quadtree::Vector2<float>(-halfWorldSize, -halfWorldSize),
        quadtree::Vector2<float>(worldSize, worldSize)
    );
    m_nodeQuadtree = std::make_unique<quadtree::Quadtree<NodeQuadtreeData, GetNodeBox>>(worldBounds);

    for (const auto &item : items) {
        m_nodeQuadtree->add(item);
    }
    m_quadtreeBuiltForViewCount = m_canvasViewRebuildCount;
}

std::vector<NodeQuadtreeData> FactoryNodeEditor::getVisibleNodes(const ImVec2& viewMin, const ImVec2& viewMax) {
    if (!m_nodeQuadtree) {
        return {};
    }

    if (!std::isfinite(viewMin.x) || !std::isfinite(viewMin.y) ||
        !std::isfinite(viewMax.x) || !std::isfinite(viewMax.y)) {
        return {};
    }

    // Add padding to the view to catch partially visible nodes and their floating outside pin labels (REV-5).
    const float padding = 160.0f;
    const auto qtBox = m_nodeQuadtree->getBox();

    // Clamp the query box to the quadtree bounds to avoid floating-point overflow on extreme zooms
    float minX = std::max(viewMin.x - padding, qtBox.left);
    float minY = std::max(viewMin.y - padding, qtBox.top);
    float maxX = std::min(viewMax.x + padding, qtBox.getRight());
    float maxY = std::min(viewMax.y + padding, qtBox.getBottom());

    if (maxX <= minX || maxY <= minY) {
        return {};
    }

    quadtree::Box<float> viewBox(minX, minY, maxX - minX, maxY - minY);
    return m_nodeQuadtree->query(viewBox);
}


bool FactoryNodeEditor::segmentIntersectsAABB(ImVec2 p1, ImVec2 p2, ImVec2 boxMin, ImVec2 boxMax) {
    if (!std::isfinite(p1.x) || !std::isfinite(p1.y) ||
        !std::isfinite(p2.x) || !std::isfinite(p2.y) ||
        !std::isfinite(boxMin.x) || !std::isfinite(boxMin.y) ||
        !std::isfinite(boxMax.x) || !std::isfinite(boxMax.y)) {
        return false;
    }

    if (boxMin.x > boxMax.x) std::swap(boxMin.x, boxMax.x);
    if (boxMin.y > boxMax.y) std::swap(boxMin.y, boxMax.y);

    float dx = p2.x - p1.x;
    float dy = p2.y - p1.y;

    float tMin = 0.0f;
    float tMax = 1.0f;

    // X axis slab
    if (std::abs(dx) < 1e-7f) {
        if (p1.x < boxMin.x || p1.x > boxMax.x) {
            return false;
        }
    } else {
        float invDx = 1.0f / dx;
        float t1 = (boxMin.x - p1.x) * invDx;
        float t2 = (boxMax.x - p1.x) * invDx;
        if (t1 > t2) std::swap(t1, t2);
        tMin = std::max(tMin, t1);
        tMax = std::min(tMax, t2);
        if (tMin > tMax) return false;
    }

    // Y axis slab
    if (std::abs(dy) < 1e-7f) {
        if (p1.y < boxMin.y || p1.y > boxMax.y) {
            return false;
        }
    } else {
        float invDy = 1.0f / dy;
        float t1 = (boxMin.y - p1.y) * invDy;
        float t2 = (boxMax.y - p1.y) * invDy;
        if (t1 > t2) std::swap(t1, t2);
        tMin = std::max(tMin, t1);
        tMax = std::min(tMax, t2);
        if (tMin > tMax) return false;
    }

    return true;
}


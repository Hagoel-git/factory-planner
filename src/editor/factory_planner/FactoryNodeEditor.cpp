#define IMGUI_DEFINE_MATH_OPERATORS
#include "FactoryNodeEditor.h"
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
#include <limits>
#include <unordered_set>

#include "common/IdUtils.h"
#include "common/CopyBuffer.h"
#include "common/FilesystemUtils.h"
#include "common/NumberFormat.h"
#include "core/graph/NodeLayout.h"
#include "editor/Theme.h"
#include "editor/widgets/VectorIcons.h"
#include "services/FontRegistry.h"
#include "services/IconCache.h"
#include "services/NotificationManager.h"
#include "services/ProjectIo.h"
#include "services/SettingsManager.h"
namespace ed = ax::NodeEditor;

namespace {
constexpr float kMaxCanvasCoord = 500000000.0f;
constexpr float kMaxNodeDimension = 10000.0f;

void drawVectorChevron(ImDrawList* dl, ImVec2 center, float halfSize, bool pointRight, ImU32 col) {
    if (!dl) return;
    const float dx = pointRight ? halfSize * 0.55f : -halfSize * 0.55f;
    const ImVec2 p0(center.x - dx, center.y - halfSize);
    const ImVec2 p1(center.x + dx, center.y);
    const ImVec2 p2(center.x - dx, center.y + halfSize);
    dl->AddLine(p0, p1, col, 1.6f);
    dl->AddLine(p1, p2, col, 1.6f);
}

void drawVectorCloseCross(ImDrawList* dl, ImVec2 center, float radius, ImU32 col) {
    if (!dl) return;
    dl->AddLine(ImVec2(center.x - radius, center.y - radius),
                ImVec2(center.x + radius, center.y + radius), col, 1.5f);
    dl->AddLine(ImVec2(center.x + radius, center.y - radius),
                ImVec2(center.x - radius, center.y + radius), col, 1.5f);
}

void drawVectorSortArrow(ImDrawList* dl, ImVec2 center, float halfSize, bool descending, ImU32 col) {
    if (!dl) return;
    const float tipY = descending ? (center.y + halfSize) : (center.y - halfSize);
    const float tailY = descending ? (center.y - halfSize) : (center.y + halfSize);
    const float wingY = descending ? (center.y + halfSize * 0.15f) : (center.y - halfSize * 0.15f);
    dl->AddLine(ImVec2(center.x, tailY), ImVec2(center.x, tipY), col, 1.5f);
    dl->AddLine(ImVec2(center.x - halfSize * 0.65f, wingY), ImVec2(center.x, tipY), col, 1.5f);
    dl->AddLine(ImVec2(center.x + halfSize * 0.65f, wingY), ImVec2(center.x, tipY), col, 1.5f);
}

ImU32 parseHexColorU32(std::string_view hex, ImU32 fallback) {
    if (!gamedata::isValidHexColor(hex)) {
        return fallback;
    }
    auto hexDigit = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return 0;
    };
    const int r = (hexDigit(hex[1]) << 4) | hexDigit(hex[2]);
    const int g = (hexDigit(hex[3]) << 4) | hexDigit(hex[4]);
    const int b = (hexDigit(hex[5]) << 4) | hexDigit(hex[6]);
    return IM_COL32(r, g, b, 255);
}

std::string truncateTextToWidth(const std::string& text, float maxWidth) {
    if (maxWidth <= 0.0f || text.empty()) {
        return {};
    }
    if (ImGui::CalcTextSize(text.c_str()).x <= maxWidth) {
        return text;
    }
    const char* ellipsis = "...";
    const float ellipsisW = ImGui::CalcTextSize(ellipsis).x;
    if (ellipsisW >= maxWidth) {
        return ellipsis;
    }
    const float budget = maxWidth - ellipsisW;
    size_t lo = 0;
    size_t hi = text.size();
    while (lo < hi) {
        const size_t mid = lo + (hi - lo + 1) / 2;
        if (ImGui::CalcTextSize(text.c_str(), text.c_str() + mid).x <= budget) {
            lo = mid;
        } else {
            hi = mid - 1;
        }
    }
    return text.substr(0, lo) + ellipsis;
}

std::optional<double> parseOptionalFiniteDouble(std::string_view text) {
    size_t start = 0;
    while (start < text.size() && std::isspace(static_cast<unsigned char>(text[start]))) {
        ++start;
    }
    size_t end = text.size();
    while (end > start && std::isspace(static_cast<unsigned char>(text[end - 1]))) {
        --end;
    }
    if (start >= end) {
        return std::nullopt;
    }
    std::string trimmed(text.substr(start, end - start));
    char* endPtr = nullptr;
    const double val = std::strtod(trimmed.c_str(), &endPtr);
    if (endPtr == trimmed.c_str() || *endPtr != '\0' || !std::isfinite(val)) {
        return std::nullopt;
    }
    return val;
}

std::string buildRecipePortChipTooltip(
    const GameData& gameData,
    const gamedata::RecipePort& port,
    const std::string& amountStr) {
    std::string name;
    if (port.res.has_value() && !port.res->empty()) {
        if (const Resource* res = gameData.findResource(*port.res)) {
            name = res->name;
        } else {
            name = *port.res;
        }
    } else if (port.resource_param.has_value() && !port.resource_param->empty()) {
        name = "Dynamic (" + *port.resource_param + ")";
    } else {
        name = "Dynamic resource";
    }
    std::string tip = name + ": " + amountStr + " per craft";
    if (port.chance < 1.0 - 1e-6) {
        tip += "\nChance: " + numfmt::formatNumber(port.chance * 100.0, numfmt::DisplayPrecision::Auto) + "%";
    }
    if (port.catalyst > 1e-9) {
        tip += "\nCatalyst (non-consumed): " + numfmt::formatNumber(port.catalyst, numfmt::DisplayPrecision::Auto);
    }
    return tip;
}

std::string buildSetupChipTooltip(const GameData& gameData, const gamedata::SetupItem& item) {
    std::string name = item.resource;
    if (const Resource* res = gameData.findResource(item.resource)) {
        name = res->name;
    }
    return "Setup: " + name + " x" +
           numfmt::formatNumber(item.amount, numfmt::DisplayPrecision::Auto) +
           " (non-consumed)";
}

ImVec2 resolveNodeSizeForBounds(const Node& node, const FactoryGraph& graph) {
    if (std::isfinite(node.size.x) && std::isfinite(node.size.y) &&
        node.size.x > 0.0f && node.size.y > 0.0f &&
        node.size.x <= kMaxNodeDimension && node.size.y <= kMaxNodeDimension) {
        return ImVec2(node.size.x, node.size.y);
    }
    const NodeLayout layout = computeNodeLayout(
        node, graph.getGameData(), SettingsManager::instance().getSettings().nodeDensity,
        graph.getNodeEval(node.id));
    return ImVec2(std::max(1.0f, layout.size.x), std::max(1.0f, layout.size.y));
}

std::string sanitizeScalarFormat(std::string_view fmt, bool isInt, bool isS64) {
    if (fmt.empty()) {
        return isInt ? (isS64 ? "%lld" : "%d") : "%.3g";
    }

    int specCount = 0;
    std::string normalized;
    normalized.reserve(fmt.size() + 4);

    for (size_t i = 0; i < fmt.size(); ++i) {
        if (fmt[i] != '%') {
            normalized.push_back(fmt[i]);
            continue;
        }
        if (i + 1 < fmt.size() && fmt[i + 1] == '%') {
            normalized += "%%";
            ++i;
            continue;
        }

        // Single format conversion: %[flags][width][.prec][length]spec
        size_t start = i;
        ++i;
        while (i < fmt.size() &&
               (fmt[i] == '-' || fmt[i] == '+' || fmt[i] == ' ' || fmt[i] == '#' || fmt[i] == '0')) {
            ++i;
        }
        while (i < fmt.size() && std::isdigit(static_cast<unsigned char>(fmt[i]))) {
            ++i;
        }
        if (i < fmt.size() && fmt[i] == '.') {
            ++i;
            while (i < fmt.size() && std::isdigit(static_cast<unsigned char>(fmt[i]))) {
                ++i;
            }
        }
        size_t lenStart = i;
        while (i < fmt.size() && fmt[i] == 'l') {
            ++i;
        }
        size_t lenCount = i - lenStart;
        if (i >= fmt.size() || lenCount > 2) {
            return isInt ? (isS64 ? "%lld" : "%d") : "%.3g";
        }

        char conv = fmt[i];
        ++specCount;
        if (specCount > 1) {
            return isInt ? (isS64 ? "%lld" : "%d") : "%.3g";
        }

        if (isInt) {
            if (conv != 'd' && conv != 'i') {
                return isS64 ? "%lld" : "%d";
            }
            normalized.append(fmt.substr(start, lenStart - start));
            if (isS64) {
                normalized += "ll";
            }
            normalized.push_back(conv);
        } else {
            if (conv != 'f' && conv != 'F' && conv != 'g' && conv != 'G' && conv != 'e' && conv != 'E') {
                return "%.3g";
            }
            if (lenCount > 1) {
                return "%.3g";
            }
            normalized.append(fmt.substr(start, i - start + 1));
        }
    }

    if (specCount != 1) {
        return isInt ? (isS64 ? "%lld" : "%d") : "%.3g";
    }
    return normalized;
}

std::string formatDoubleScalar(std::string_view fmt, double val) {
    std::string safeFmt = sanitizeScalarFormat(fmt, false, false);
    char buf[128];
    snprintf(buf, sizeof(buf), safeFmt.c_str(), val);
    return std::string(buf);
}

std::optional<numfmt::SiUnitSpec> resourceSiUnitSpec(const GameData& gameData, std::string_view resourceKey) {
    if (!gameData.isResourceRateInvariant(resourceKey)) {
        return std::nullopt;
    }
    return numfmt::parseSiUnit(gameData.resourceDisplayUnit(resourceKey));
}

std::string formatResourceValueWithUnit(
    const FactoryGraph& graph,
    std::string_view resourceKey,
    double canonicalRate) {
    const double displayVal = graph.toResourceDisplayRate(resourceKey, canonicalRate);
    const numfmt::DisplayPrecision precision = graph.getDisplayPrecision();
    if (const auto siSpec = resourceSiUnitSpec(graph.getGameData(), resourceKey); siSpec.has_value()) {
        return numfmt::formatSiScaled(displayVal, *siSpec, precision).combined();
    }
    return numfmt::formatNumber(displayVal, precision) + graph.formatResourceRateSpacedSuffix(resourceKey);
}

std::string formatMetricValueString(const gamedata::MetricDef& mdef, double canonicalVal, const FactoryGraph& graph) {
    return FactoryNodeEditor::formatMetricValue(mdef, canonicalVal, graph);
}

bool metricHasDisplayLocation(const gamedata::MetricDef& mdef, gamedata::MetricDisplayLocation loc) {
    return std::find(mdef.display.begin(), mdef.display.end(), loc) != mdef.display.end();
}

const gamedata::Profile* findNodeProfile(const GameData& gameData, const Node& node) {
    const Machine* machine = gameData.findMachine(node.machine_key);
    if (machine) {
        if (const auto* prof = gameData.findProfile(machine->profile)) {
            return prof;
        }
    }
    return gameData.findProfile("default");
}

std::vector<const gamedata::ParameterDef*> collectProfileParamDefs(const GameData& gameData, const Node& node) {
    std::vector<const gamedata::ParameterDef*> result;
    const gamedata::Profile* profile = findNodeProfile(gameData, node);
    if (!profile) {
        return result;
    }
    result.reserve(profile->params.size());
    for (const auto& pid : profile->params) {
        if (const auto* pdef = gameData.findParameter(pid)) {
            result.push_back(pdef);
        }
    }
    return result;
}

gamedata::ParamValue defaultFallbackParamValue(const gamedata::ParameterDef& pdef) {
    if (pdef.has_default) {
        return pdef.default_value;
    }
    switch (pdef.type) {
        case gamedata::ParameterType::Number:
        case gamedata::ParameterType::Int:
            return gamedata::ParamValue::number(0.0);
        case gamedata::ParameterType::Bool:
            return gamedata::ParamValue::boolean(false);
        case gamedata::ParameterType::Enum:
        case gamedata::ParameterType::ResourceChoice:
            return gamedata::ParamValue::null();
        case gamedata::ParameterType::Slots:
            return gamedata::ParamValue::slots({});
    }
    return gamedata::ParamValue::null();
}

gamedata::ParamValue resolveEffectiveParamValue(
    const Node& node,
    const gamedata::NodeEval* eval,
    const gamedata::ParameterDef& pdef) {
    if (eval) {
        if (auto it = eval->resolved_params.find(pdef.id); it != eval->resolved_params.end()) {
            return it->second;
        }
    }
    if (auto it = node.params.find(pdef.id); it != node.params.end()) {
        return it->second;
    }
    return defaultFallbackParamValue(pdef);
}

gamedata::ParamValue resolveEffectiveGlobalValue(
    const FactoryGraph& graph,
    const gamedata::ParameterDef& gdef) {
    const auto& resolved = graph.getResolvedGlobals();
    if (auto it = resolved.resolved_values.find(gdef.id); it != resolved.resolved_values.end()) {
        return it->second;
    }
    const auto& stored = graph.getGlobals();
    if (auto it = stored.find(gdef.id); it != stored.end()) {
        return it->second;
    }
    return defaultFallbackParamValue(gdef);
}

gamedata::UiWidget normalizeWidgetForType(
    gamedata::ParameterType type,
    gamedata::UiWidget requested,
    bool hasBoundedRange) {
    switch (type) {
        case gamedata::ParameterType::Number:
            if (requested == gamedata::UiWidget::Slider) {
                return hasBoundedRange ? gamedata::UiWidget::Slider : gamedata::UiWidget::Drag;
            }
            if (requested == gamedata::UiWidget::Drag ||
                requested == gamedata::UiWidget::Input ||
                requested == gamedata::UiWidget::Stepper) {
                return requested;
            }
            return gamedata::UiWidget::Drag;
        case gamedata::ParameterType::Int:
            if (requested == gamedata::UiWidget::Slider) {
                return hasBoundedRange ? gamedata::UiWidget::Slider : gamedata::UiWidget::Stepper;
            }
            if (requested == gamedata::UiWidget::Stepper ||
                requested == gamedata::UiWidget::Drag ||
                requested == gamedata::UiWidget::Input) {
                return requested;
            }
            return gamedata::UiWidget::Stepper;
        case gamedata::ParameterType::Bool:
            return gamedata::UiWidget::Checkbox;
        case gamedata::ParameterType::Enum:
        case gamedata::ParameterType::ResourceChoice:
            return gamedata::UiWidget::Combo;
        case gamedata::ParameterType::Slots:
            return gamedata::UiWidget::SlotRow;
    }
    return gamedata::defaultWidgetForParameterType(type);
}

std::string getOptionDisplayLabel(const gamedata::OptionSet* os, std::string_view key) {
    if (os) {
        if (const auto* opt = os->findOption(key)) {
            if (!opt->label.empty()) return opt->label;
        }
    }
    return std::string(key);
}

std::string getResourceDisplayName(const GameData& gameData, std::string_view resId) {
    if (const Resource* res = gameData.findResource(resId)) {
        if (!res->name.empty()) return res->name;
    }
    return std::string(resId);
}

const char* evalStatusLabel(gamedata::EvalStatus st) {
    switch (st) {
        case gamedata::EvalStatus::OK: return "OK";
        case gamedata::EvalStatus::WARNING: return "WARNING";
        case gamedata::EvalStatus::BLOCKED: return "BLOCKED";
        case gamedata::EvalStatus::ERROR: return "ERROR";
    }
    return "OK";
}

ImVec4 evalStatusColor(gamedata::EvalStatus st) {
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    switch (st) {
        case gamedata::EvalStatus::OK:      return pal.statusOk;
        case gamedata::EvalStatus::WARNING: return pal.statusWarning;
        case gamedata::EvalStatus::BLOCKED: return pal.statusBottleneck;
        case gamedata::EvalStatus::ERROR:   return pal.statusError;
    }
    return pal.textPrimary;
}

void drawStatusPill(const char* text, const ImVec4& accentColor) {
    if (!text || text[0] == '\0') return;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float fontSize = std::max(10.0f, ImGui::GetFontSize() * 0.82f);
    ImFont* font = ImGui::GetFont();
    const ImVec2 textSize = font
        ? font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, text)
        : ImGui::CalcTextSize(text);
    const ImVec2 pad(5.0f, 1.5f);
    const ImVec2 pillSize(textSize.x + pad.x * 2.0f, textSize.y + pad.y * 2.0f);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::Dummy(pillSize);
    if (dl) {
        const ImVec4 fill(accentColor.x, accentColor.y, accentColor.z, 0.18f);
        const ImVec4 border(accentColor.x, accentColor.y, accentColor.z, 0.65f);
        dl->AddRectFilled(pos, pos + pillSize, ImGui::GetColorU32(fill), 3.0f);
        dl->AddRect(pos, pos + pillSize, ImGui::GetColorU32(border), 3.0f, 0, 1.0f);
        dl->AddText(font, fontSize, pos + pad, ImGui::GetColorU32(accentColor), text);
    }
}

std::string toLowerAsciiLocal(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}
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

        m_nextAutosaveTime = std::chrono::steady_clock::now() +
                           std::chrono::minutes(std::max(1, SettingsManager::instance().getSettings().autoSaveIntervalMinutes));

        ed::Config cfg = ed::Config();
        cfg.DisableInternalFitView = true;
        cfg.ShowGrid = SettingsManager::instance().getSettings().showGrid;
        cfg.NavigateButtonIndex = SettingsManager::instance().getSettings().navigationButtonIndex;
        cfg.LinkStyle = SettingsManager::instance().getSettings().linkStyle;
        m_context = ed::CreateEditor(&cfg);
        ed::SetCurrentEditor(m_context);

        auto& ed_style = ed::GetStyle();
        ed_style.NodePadding = ImVec4(2,6,2,6);
        ed_style.NodeRounding = 2.0f;
        ed_style.PinRounding = 0.0f;
        ed_style.NodeBorderWidth = 1.0f;
        ed_style.HoveredNodeBorderWidth = 1.5f;
        ed_style.HoverNodeBorderOffset = ed_style.NodeBorderWidth;
        ed_style.SelectedNodeBorderWidth = 1.5f;
        ed_style.SelectedNodeBorderOffset = ed_style.NodeBorderWidth;
        ed_style.PinRadius = 0.0f;
        ed_style.PivotAlignment = ImVec2(0.5f, 0.5f);

        ed_style.FlowDuration = 6.0f;

        if (std::filesystem::exists(projectFilePath)) {
            if (!ProjectIO::loadProject(projectFilePath, *m_graph)) {
                m_loadedSuccessfully = false;
            }
        }

        // Register package with IconCache and build RecipeSearchIndex after final GameData is loaded.
        m_iconPackageId = IconCache::instance().registerPackage(m_graph->getGameData());
        m_resolvedTotalsSectionDefs = resolveTotalsSections(m_graph->getGameData());
        m_customPanelCaches.assign(m_graph->getGameData().panels.size(), CachedScopedPanel{});
        {
            const auto indexStart = std::chrono::steady_clock::now();
            m_recipeSearchIndex = gamedata::RecipeSearchIndex::build(m_graph->getGameData());
            const double indexMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - indexStart).count();
            LOG(INFO) << "Built RecipeSearchIndex for " << m_recipeSearchIndex.recipeCount()
                      << " recipes in " << indexMs << " ms.";
        }

        // Initialize quadtree dynamically based on graph nodes or default minimum size
        rebuildQuadtree();

        runSolve(/*updateDebugTiming=*/true);

        m_quadtreeNeedsRebuild = true;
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

FactoryNodeEditor::~FactoryNodeEditor() {
    // Clear graph and solver
    if (m_graph) m_graph->clear();
    m_solver = nullptr;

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

void FactoryNodeEditor::syncSelectionCache() {
    if (!m_context) return;
    std::vector<uint64_t> nextNodes;
    std::vector<uint64_t> nextLinks;
    const int selCount = ed::GetSelectedObjectCount();
    if (selCount > 0) {
        std::vector<ed::NodeId> selEdNodes(static_cast<size_t>(selCount));
        const int numNodes = ed::GetSelectedNodes(selEdNodes.data(), selCount);
        nextNodes.reserve(static_cast<size_t>(std::max(0, numNodes)));
        for (int i = 0; i < numNodes; ++i) {
            const uint64_t nid = IdUtils::fromNodeId(selEdNodes[i]);
            if (m_graph && m_graph->getNode(nid) != nullptr) {
                nextNodes.push_back(nid);
            }
        }
        std::sort(nextNodes.begin(), nextNodes.end());
        nextNodes.erase(std::unique(nextNodes.begin(), nextNodes.end()), nextNodes.end());

        std::vector<ed::LinkId> selEdLinks(static_cast<size_t>(selCount));
        const int numLinks = ed::GetSelectedLinks(selEdLinks.data(), selCount);
        nextLinks.reserve(static_cast<size_t>(std::max(0, numLinks)));
        for (int i = 0; i < numLinks; ++i) {
            const uint64_t lid = IdUtils::fromLinkId(selEdLinks[i]);
            if (m_graph && m_graph->getConnection(lid) != nullptr) {
                nextLinks.push_back(lid);
            }
        }
        std::sort(nextLinks.begin(), nextLinks.end());
        nextLinks.erase(std::unique(nextLinks.begin(), nextLinks.end()), nextLinks.end());
    }

    if (nextNodes != m_selectedNodeIds || nextLinks != m_selectedLinkIds) {
        m_selectedNodeIds = std::move(nextNodes);
        m_selectedLinkIds = std::move(nextLinks);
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
    m_explorerCacheTopologyGen = topoGen;
    m_explorerCacheSolveGen = m_solveGen;
    m_explorerCacheQuery = std::string(curQuery);
    ++m_explorerRecomputeCount;
}

void FactoryNodeEditor::ensureSharedInspectorCacheFresh() const {
    if (!m_graph) return;
    const uint64_t topoGen = m_graph->getTopologyGen();
    if (topoGen == m_sharedCacheTopologyGen &&
        m_solveGen == m_sharedCacheSolveGen &&
        m_selectionGen == m_sharedCacheSelectionGen) {
        return;
    }
    m_cachedSharedInspector = computeSharedInspectorData(*m_graph, m_selectedNodeIds);
    m_sharedCacheTopologyGen = topoGen;
    m_sharedCacheSolveGen = m_solveGen;
    m_sharedCacheSelectionGen = m_selectionGen;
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
    if (cache.valid &&
        cache.topologyGen == topoGen &&
        cache.solveGen == m_solveGen &&
        cache.globalsRevision == globRev &&
        cache.scope == m_totalsScope &&
        selectionMatches) {
        return;
    }
    cache.data = computeScopedTotals(*m_graph, *m_solver, m_totalsScope, m_selectedNodeIds, sectionDefs);
    cache.topologyGen = topoGen;
    cache.solveGen = m_solveGen;
    cache.globalsRevision = globRev;
    cache.selectionGen = m_selectionGen;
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
    if (m_groupTooltipCache.valid &&
        m_groupTooltipCache.topologyGen == topoGen &&
        m_groupTooltipCache.solveGen == m_solveGen &&
        m_groupTooltipCache.globalsRevision == globRev &&
        m_groupTooltipCache.scope == m_totalsScope &&
        selectionMatches &&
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
    m_groupTooltipCache.scope = m_totalsScope;
    m_groupTooltipCache.panelSlot = panelSlot;
    m_groupTooltipCache.sectionIndex = sectionIndex;
    m_groupTooltipCache.bucketKey = row.bucket_key;
    m_groupTooltipCache.valid = true;
    ++m_groupTooltipRecomputeCount;
    return m_groupTooltipCache.data;
}

bool FactoryNodeEditor::hasAnyGlobalsSectionInTotals() const {
    for (const auto& sec : m_resolvedTotalsSectionDefs) {
        if (sec.kind == gamedata::PanelBlockKind::GlobalsGroup) {
            return true;
        }
    }
    return false;
}

bool FactoryNodeEditor::customPanelHasGlobalsSection(size_t panelIndex) const {
    if (!m_graph) return false;
    const auto& panels = m_graph->getGameData().panels;
    if (panelIndex >= panels.size()) return false;
    for (const auto& sec : panels[panelIndex].sections) {
        if (sec.kind == gamedata::PanelBlockKind::GlobalsGroup) {
            return true;
        }
    }
    return false;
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

    if (!m_autosaveSuspended && std::chrono::steady_clock::now() > m_nextAutosaveTime && SettingsManager::instance().getSettings().autoSaveEnabled) {
        if (m_isDirty && !m_projectFilePath.empty()) {
            LOG(INFO) << "Auto-saved project: " << m_projectFilePath;
            save();
        }
        m_nextAutosaveTime = std::chrono::steady_clock::now() +
                           std::chrono::minutes(std::max(1, SettingsManager::instance().getSettings().autoSaveIntervalMinutes));
    }

    ed::SetCurrentEditor(m_context);

    updateDebugInfo();

    ImVec2 avail = ImGui::GetContentRegionAvail();
    ImVec2 canvasSize(std::max(4.0f, avail.x), std::max(4.0f, avail.y));

    m_windowPos = ImGui::GetCursorScreenPos();
    m_windowSize = canvasSize;

    ed::Begin(m_editorName.c_str(), canvasSize);

    // Check if any node is placed or dragged outside current quadtree bounds
    if (!m_quadtreeNeedsRebuild && m_nodeQuadtree) {
        auto bounds = m_nodeQuadtree->getBox();
        for (const auto &node : m_graph->getNodes()) {
            const ImVec2 nodePos(node.position.x, node.position.y);
            if (!std::isfinite(nodePos.x) || !std::isfinite(nodePos.y) ||
                std::abs(nodePos.x) >= kMaxCanvasCoord || std::abs(nodePos.y) >= kMaxCanvasCoord) {
                m_quadtreeNeedsRebuild = true;
                break;
            }
            const ImVec2 nodeSize = resolveNodeSizeForBounds(node, *m_graph);
            quadtree::Box<float> nodeBox(quadtree::Vector2<float>(nodePos.x, nodePos.y),
                                         quadtree::Vector2<float>(nodeSize.x, nodeSize.y));
            if (!bounds.contains(nodeBox)) {
                m_quadtreeNeedsRebuild = true;
                break;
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
    if (m_isFocused) {
        handleUserInteractions();
        handleContextMenus();
    }
    handlePopups();

    syncSelectionCache();
    {
        float zoom = ed::GetCurrentZoom();
        if (std::isfinite(zoom) && zoom > 0.0f) {
            m_lastZoom = zoom;
        }
    }

    ed::End(); // End node editor

    // Apply live drag updates and commit finished drags reported by DragAction
    {
        bool dragFinished = false;
        int draggedCount = ed::QueryDraggedNodes(nullptr, 0, &dragFinished);
        if (draggedCount > 0) {
            std::vector<ed::DraggedNode> dragged(static_cast<size_t>(draggedCount));
            draggedCount = ed::QueryDraggedNodes(dragged.data(), draggedCount, &dragFinished);
            dragged.resize(static_cast<size_t>(std::max(0, draggedCount)));

            std::unordered_map<uint64_t, Vec2> draggedNodeDeltas;
            draggedNodeDeltas.reserve(dragged.size());

            bool anyPosChanged = false;
            for (const auto& dn : dragged) {
                const uint64_t nid = IdUtils::fromNodeId(dn.Id);
                if (Node* n = m_graph->getNode(nid)) {
                    const Vec2 startPos{dn.StartPosition.x, dn.StartPosition.y};
                    const Vec2 newPos{dn.CurrentPosition.x, dn.CurrentPosition.y};
                    if (startPos.isFinite() && newPos.isFinite()) {
                        draggedNodeDeltas[nid] = newPos - startPos;
                        if (n->position != newPos) {
                            n->position = newPos;
                            anyPosChanged = true;
                        }
                    }
                }
            }

            // Capture initial waypoints on first frame of a node drag for live co-translation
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
                m_nodeDragTrackingActive = true;
            }

            // Live co-translation of waypoints whose both endpoint nodes are dragged together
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

            if (anyPosChanged) {
                m_quadtreeNeedsRebuild = true;
                m_staggerDirty = true;
            }

            if (dragFinished) {
                std::vector<NodeMoveSpec> moves;
                moves.reserve(dragged.size());
                for (const auto& dn : dragged) {
                    const uint64_t nid = IdUtils::fromNodeId(dn.Id);
                    if (!m_graph->getNode(nid)) continue;
                    const Vec2 startPos{dn.StartPosition.x, dn.StartPosition.y};
                    const Vec2 finalPos{dn.CurrentPosition.x, dn.CurrentPosition.y};
                    if (startPos.isFinite() && finalPos.isFinite() && startPos != finalPos) {
                        moves.push_back(NodeMoveSpec{nid, startPos, finalPos});
                    }
                }
                if (auto cmd = buildMoveNodesWithWaypointsCommand(*m_graph, moves, &m_dragInitialWaypoints)) {
                    executeCommand(std::move(cmd));
                }
                m_dragInitialWaypoints.clear();
                m_nodeDragTrackingActive = false;
                m_staggerDirty = true;
            }
        } else if (m_nodeDragTrackingActive) {
            for (const auto& [connId, initialWps] : m_dragInitialWaypoints) {
                m_graph->setConnectionWaypoints(connId, initialWps);
            }
            m_dragInitialWaypoints.clear();
            m_nodeDragTrackingActive = false;
        }
    }

    // Apply live & finished waypoint drags reported by DragAction (including drag-on-label to create waypoint)
    {
        ed::DraggedWaypoint draggedWp;
        bool wpDragFinished = false;
        if (ed::QueryDraggedWaypoint(&draggedWp, &wpDragFinished) && draggedWp.Index >= 0) {
            const uint64_t connId = IdUtils::fromLinkId(draggedWp.Link);
            const size_t wpIdx = static_cast<size_t>(draggedWp.Index);
            const Vec2 startPos{draggedWp.StartPosition.x, draggedWp.StartPosition.y};
            const Vec2 curPos{draggedWp.CurrentPosition.x, draggedWp.CurrentPosition.y};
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
                            m_pendingSelectWaypoint = std::make_pair(connId, static_cast<int>(commitIdx));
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
        } else if (m_liveCreatedWaypoint.has_value()) {
            // Live label-create drag aborted without dragFinished: roll back preview waypoint
            m_graph->removeConnectionWaypoint(
                m_liveCreatedWaypoint->first, m_liveCreatedWaypoint->second);
            m_liveCreatedWaypoint.reset();
        }
    }

    // Handle Delete key on a selected waypoint handle
    {
        ed::LinkId deletedWpLink = ed::LinkId::Invalid;
        int deletedWpIdx = -1;
        if (ed::QueryDeletedWaypoint(&deletedWpLink, &deletedWpIdx) && deletedWpIdx >= 0) {
            const uint64_t connId = IdUtils::fromLinkId(deletedWpLink);
            if (const Connection* conn = m_graph->getConnection(connId)) {
                const size_t idx = static_cast<size_t>(deletedWpIdx);
                if (idx < conn->waypoints.size()) {
                    executeCommand(std::make_unique<RemoveWaypointCommand>(connId, idx, conn->waypoints[idx]));
                }
            }
        }
    }

    // Handle double-click on waypoint (delete) or link segment (insert waypoint)
    if (m_isFocused && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        ed::LinkId dblWpLink = ed::LinkId::Invalid;
        int dblWpIdx = -1;
        if (ed::GetDoubleClickedWaypoint(&dblWpLink, &dblWpIdx) && dblWpIdx >= 0) {
            const uint64_t connId = IdUtils::fromLinkId(dblWpLink);
            if (const Connection* conn = m_graph->getConnection(connId)) {
                const size_t idx = static_cast<size_t>(dblWpIdx);
                if (idx < conn->waypoints.size()) {
                    executeCommand(std::make_unique<RemoveWaypointCommand>(connId, idx, conn->waypoints[idx]));
                    ed::ClearSelectedWaypoint();
                }
            }
        } else {
            ed::LinkId dblLink = ed::LinkId::Invalid;
            ImVec2 dblPos(0.0f, 0.0f);
            int insertIdx = -1;
            if (ed::GetDoubleClickedLinkInfo(&dblLink, &dblPos, &insertIdx)) {
                const uint64_t connId = IdUtils::fromLinkId(dblLink);
                if (const Connection* conn = m_graph->getConnection(connId)) {
                    const Vec2 wpPos{dblPos.x, dblPos.y};
                    if (wpPos.isFinite()) {
                        const size_t clampedIdx = (insertIdx >= 0)
                            ? std::min(static_cast<size_t>(insertIdx), conn->waypoints.size())
                            : conn->waypoints.size();
                        executeCommand(std::make_unique<AddWaypointCommand>(connId, clampedIdx, wpPos));
                        m_pendingSelectWaypoint = std::make_pair(connId, static_cast<int>(clampedIdx));
                    }
                }
            }
        }
    }

    // Show link hover tooltip (always visible on hover, even when zoomed out or wire is short)
    if (!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        ed::LinkId hoveredLink = ed::GetHoveredLink();
        if (hoveredLink != ed::LinkId::Invalid) {
            ed::LinkId hoveredWpLink = ed::LinkId::Invalid;
            int hoveredWpIdx = -1;
            const bool hoveringWp = ed::GetHoveredWaypoint(&hoveredWpLink, &hoveredWpIdx);
            ed::LinkId hoveredLblLink = ed::LinkId::Invalid;
            const bool hoveringLabel = ed::GetHoveredLinkLabel(&hoveredLblLink);
            if (const Connection* conn = m_graph->getConnection(IdUtils::fromLinkId(hoveredLink))) {
                const std::string tip = buildLinkTooltipText(*conn, hoveringWp, hoveringLabel);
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
    }

    ed::SetCurrentEditor(nullptr);
}

bool FactoryNodeEditor::save() {
    commitPendingEdits();
    if (!m_loadedSuccessfully || m_projectFilePath.empty()) {
        LOG(WARNING) << "Save refused: editor was not loaded successfully or path is empty: " << m_projectFilePath;
        return false;
    }
    if (ProjectIO::saveProject(m_projectFilePath, *m_graph, this->m_context)) {
        m_isDirty = false;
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
    commitPendingEdits();
    if (ProjectIO::saveProject(resolvedPath, *m_graph, this->m_context)) {
        if (mode == SaveAsMode::SwitchToNewFile) {
            m_projectFilePath = resolvedPath;
            m_editorName = resolvedPath.stem().string();
            m_isDirty = false;
            m_loadedSuccessfully = true;
        }
        LOG(INFO) << "Project saved as: " << resolvedPath;
        return true;
    }
    LOG(ERROR) << "Failed to save project as: " << resolvedPath;
    return false;
}

void FactoryNodeEditor::copy(CopyBuffer &copy_buffer) {
    std::vector<ed::NodeId> selectedNodes;
    selectedNodes.resize(ed::GetSelectedObjectCount());
    int nodeCount = ed::GetSelectedNodes(selectedNodes.data(), static_cast<int>(selectedNodes.size()));
    selectedNodes.resize(nodeCount);

    if (nodeCount == 0) return;

    commitPendingEdits();
    copy_buffer.clear();

    copy_buffer.gameId = m_graph->getGameData().game.id;
    copy_buffer.gameName = m_graph->getGameData().game.name;
    copy_buffer.sourceEditor = this;

    for (const auto &nodeId : selectedNodes) {
        uint64_t nodeIdInt = IdUtils::fromNodeId(nodeId);
        auto node = m_graph->getNode(nodeIdInt);
        if (!node) continue; // Skip invalid nodes

        Node copiedNode = *node;
        if (!copiedNode.position.isFinite() ||
            std::abs(copiedNode.position.x) >= kMaxCanvasCoord ||
            std::abs(copiedNode.position.y) >= kMaxCanvasCoord) {
            copiedNode.position = Vec2{0.0f, 0.0f};
        }
        copy_buffer.nodes[nodeIdInt] = std::move(copiedNode); // Copy node (includes position)

        for (const auto &portId : node->input_ports) {
            auto port = m_graph->getPort(portId);
            if (port) {
                copy_buffer.ports[portId] = *port; // Copy input port
                for (const auto &conn : m_graph->getConnectionsForPort(portId)) {
                        copy_buffer.connections.insert(*conn); // Copy incoming connection

                }
            }
        }
        for (const auto &portId : node->output_ports) {
            auto port = m_graph->getPort(portId);
            if (port) {
                copy_buffer.ports[portId] = *port; // Copy output port
                for (const auto &conn : m_graph->getConnectionsForPort(portId)) {
                        copy_buffer.connections.insert(*conn); // Copy incoming connection

                }
            }
        }
    }
    VLOG(1) << "Copied " << copy_buffer.nodes.size() << " nodes to clipboard. At " << m_editorName;
}

void FactoryNodeEditor::cut(CopyBuffer &copyBuffer) {
    copy(copyBuffer);

    if (copyBuffer.isEmpty()) return;

    auto cmd = std::make_unique<CompositeCommand>("Cut Nodes");

    for (const auto &pair : copyBuffer.nodes) {
        uint64_t nodeId = pair.first;
        cmd->addCommand(std::make_unique<RemoveNodeCommand>(nodeId));
    }
    executeCommand(std::move(cmd));
    ed::ClearSelection();
    syncSelectionCache();
    VLOG(1) << "Cut " << copyBuffer.nodes.size() << " nodes to clipboard. At " << m_editorName;
}

void FactoryNodeEditor::paste(const CopyBuffer &copy_buffer, bool mapExternalConnections) {
    if (copy_buffer.isEmpty()) return;

    const bool gameIdMismatch = !copy_buffer.gameId.empty() &&
                                !m_graph->getGameData().game.id.empty() &&
                                copy_buffer.gameId != m_graph->getGameData().game.id;
    const bool gameNameMismatch = copy_buffer.gameId.empty() &&
                                  copy_buffer.gameName != m_graph->getGameData().game.name;
    if (gameIdMismatch || gameNameMismatch) {
        NotificationManager::instance().addNotification(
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

    const auto& gameData = m_graph->getGameData();
    std::unordered_set<uint64_t> validNodeIds;
    int skippedNodes = 0;

    for (const auto& [id, node] : copy_buffer.nodes) {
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
    if (filteredBuffer.nodes.empty()) {
        if (skippedNodes > 0) {
            NotificationManager::instance().addNotification("Paste Failed", "All " + std::to_string(skippedNodes) + " copied nodes contained invalid recipes/machines for this game version.", NotificationType::Warning);
        }
        return;
    }

    for (const auto& conn : copy_buffer.connections) {
        // Check if the ports exist in the source buffer at all
        bool fromInSource = copy_buffer.ports.count(conn.from_port);
        bool toInSource = copy_buffer.ports.count(conn.to_port);

        // Check if they are valid (i.e., belong to a node we are actually pasting)
        bool fromValid = fromInSource && validNodeIds.count(copy_buffer.ports.at(conn.from_port).node_id);
        bool toValid = toInSource && validNodeIds.count(copy_buffer.ports.at(conn.to_port).node_id);

        // A port is skipped if it WAS in the buffer but is NOT valid
        bool fromSkipped = fromInSource && !fromValid;
        bool toSkipped = toInSource && !toValid;

        // Only keep connections where neither side refers to a skipped/invalid node
        if (!fromSkipped && !toSkipped) {
            filteredBuffer.connections.insert(conn);
        }
    }

    if (skippedNodes > 0) {
        NotificationManager::instance().addNotification("Partial Paste", std::to_string(skippedNodes) + " node(s) were skipped because their recipes or machines don't exist in this game data.", NotificationType::Warning);
    }

    executeCommand(std::make_unique<PasteCommand>(filteredBuffer, mapExternalConnections));
    syncSelectionCache();
    VLOG(1) << "Pasted " << filteredBuffer.nodes.size() << " nodes from clipboard. At " << m_editorName;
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

    // Keep only internal connections between selected nodes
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
    for (const auto& [_, n] : localBuf.nodes) {
        const Vec2 p = n.position.isFinite() ? n.position : Vec2{0.0f, 0.0f};
        center.x += p.x;
        center.y += p.y;
    }
    const float invCount = 1.0f / static_cast<float>(localBuf.nodes.size());
    center.x *= invCount;
    center.y *= invCount;

    constexpr float kDuplicateOffset = 32.0f;
    executeCommand(std::make_unique<PasteCommand>(
        std::move(localBuf), /*mapExternalConnections=*/false,
        Vec2{center.x + kDuplicateOffset, center.y + kDuplicateOffset}));
    syncSelectionCache();
    ed::SetCurrentEditor(prevCtx);
    VLOG(1) << "Duplicated selection (+32, +32) in editor: " << m_editorName;
}

void FactoryNodeEditor::selectAll() {
    ed::ClearSelection();
    for (const auto &node : m_graph->getNodes()) {
        ed::SelectNode(IdUtils::toNodeId(node.id), true); // Select all nodes
    }
    syncSelectionCache();
    VLOG(1) << "Selected all nodes in the graph. At " << m_editorName;
}

void FactoryNodeEditor::toggleMuteSelectedNodes() {
    if (!m_context || !m_graph) return;
    commitPendingEdits();
    ed::SetCurrentEditor(m_context);
    std::vector<ed::NodeId> selectedNodes;
    selectedNodes.resize(static_cast<size_t>(std::max(0, ed::GetSelectedObjectCount())));
    int nodeCount = ed::GetSelectedNodes(selectedNodes.data(), static_cast<int>(selectedNodes.size()));
    selectedNodes.resize(static_cast<size_t>(std::max(0, nodeCount)));
    ed::SetCurrentEditor(nullptr);
    if (selectedNodes.empty()) return;

    std::vector<uint64_t> validIds;
    validIds.reserve(selectedNodes.size());
    bool anyUnmuted = false;
    for (ed::NodeId nid : selectedNodes) {
        const uint64_t id = IdUtils::fromNodeId(nid);
        if (const Node* n = m_graph->getNode(id)) {
            validIds.push_back(id);
            if (!n->muted) {
                anyUnmuted = true;
            }
        }
    }
    if (validIds.empty()) return;

    const bool targetMuted = anyUnmuted;
    if (validIds.size() == 1) {
        if (const Node* n = m_graph->getNode(validIds[0]); n && n->muted != targetMuted) {
            executeCommand(std::make_unique<ToggleNodeMutedCommand>(validIds[0], n->muted, targetMuted));
        }
        return;
    }

    auto cmd = std::make_unique<CompositeCommand>(targetMuted ? "Mute Nodes" : "Unmute Nodes");
    for (uint64_t id : validIds) {
        if (const Node* n = m_graph->getNode(id); n && n->muted != targetMuted) {
            cmd->addCommand(std::make_unique<ToggleNodeMutedCommand>(id, n->muted, targetMuted));
        }
    }
    executeCommand(std::move(cmd));
}

void FactoryNodeEditor::openMachineConstraintPopover(uint64_t nodeId, const ImVec2& anchorScreenPos) {
    commitActiveMachineConstraintEdit();
    m_machineConstraintNodeId = nodeId;
    m_machineConstraintPopoverPos = anchorScreenPos;
    m_openMachineConstraintPopover = true;
    m_isMachineConstraintPopoverInitialized = false;
}

void FactoryNodeEditor::showFlow() {
    ed::SetCurrentEditor(m_context);
    m_flowAnimationUntil = glfwGetTime() + static_cast<double>(ed::GetStyle().FlowDuration);
    for (const auto& connection : m_graph->getConnections()) {
        ed::Flow(IdUtils::toLinkId(connection.id)); // Show flow for all connections
    }
}

void FactoryNodeEditor::fitView(bool force) {
    const auto& allNodes = m_graph->getNodes();

    if (!force && allNodes.size() > 1000) {
        m_showFitViewConfirmation = true;
        return;
    }

    ed::SetCurrentEditor(m_context);
    m_navigationAnimationUntil = glfwGetTime() + static_cast<double>(ed::GetStyle().ScrollDuration);

    if (!allNodes.empty()) {
        ImRect contentBounds;
        bool isFirstNode = true;

        for (const auto& node : allNodes) {
            const ImVec2 nodePos(node.position.x, node.position.y);
            if (!std::isfinite(nodePos.x) || !std::isfinite(nodePos.y) ||
                std::abs(nodePos.x) >= kMaxCanvasCoord || std::abs(nodePos.y) >= kMaxCanvasCoord) {
                continue;
            }
            const ImVec2 nodeSize = resolveNodeSizeForBounds(node, *m_graph);
            ImRect nodeBounds(nodePos, nodePos + nodeSize);

            if (isFirstNode) {
                contentBounds = nodeBounds;
                isFirstNode = false;
            } else {
                contentBounds.Add(nodeBounds);
            }
        }

        if (!isFirstNode) {
            // Add some padding so nodes aren't right at the edge of the view
            const float padding = 100.0f;
            contentBounds.Min.x -= padding;
            contentBounds.Min.y -= padding;
            contentBounds.Max.x += padding;
            contentBounds.Max.y += padding;

            ed::NavigateTo(contentBounds);
        }
    } else {
        ed::NavigateToContent();
    }
}

void FactoryNodeEditor::fitSelection() {
    if (!m_context || !m_graph) return;
    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(m_context);
    syncSelectionCache();

    if (m_selectedNodeIds.empty()) {
        ed::SetCurrentEditor(prevCtx);
        fitView();
        return;
    }

    ImRect bounds;
    bool first = true;
    for (uint64_t nid : m_selectedNodeIds) {
        const Node* node = m_graph->getNode(nid);
        if (!node) continue;
        const ImVec2 pos(node->position.x, node->position.y);
        if (!std::isfinite(pos.x) || !std::isfinite(pos.y) ||
            std::abs(pos.x) >= kMaxCanvasCoord || std::abs(pos.y) >= kMaxCanvasCoord) {
            continue;
        }
        const ImVec2 sz = resolveNodeSizeForBounds(*node, *m_graph);
        const ImRect nodeRect(pos, pos + sz);
        if (first) {
            bounds = nodeRect;
            first = false;
        } else {
            bounds.Add(nodeRect);
        }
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
    if (!m_context || !m_graph) return;
    const Node* node = m_graph->getNode(nodeId);
    if (!node) return;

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
        m_navigationAnimationUntil = glfwGetTime() + static_cast<double>(ed::GetStyle().ScrollDuration);
        ed::NavigateTo(bounds, zoomToFit);
    }
    ed::SetCurrentEditor(prevCtx);
}

void FactoryNodeEditor::focusConnection(uint64_t connId) {
    if (!m_context || !m_graph) return;
    const Connection* conn = m_graph->getConnection(connId);
    if (!conn) return;

    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(m_context);
    ed::SelectLink(IdUtils::toLinkId(connId), /*append=*/false);
    syncSelectionCache();

    const Port* fromPort = m_graph->getPort(conn->from_port);
    const Port* toPort = m_graph->getPort(conn->to_port);
    const Node* fromNode = fromPort ? m_graph->getNode(fromPort->node_id) : nullptr;
    const Node* toNode = toPort ? m_graph->getNode(toPort->node_id) : nullptr;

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
        m_navigationAnimationUntil = glfwGetTime() + static_cast<double>(ed::GetStyle().ScrollDuration);
        ed::NavigateTo(bounds, /*zoomIn=*/false);
    }
    ed::SetCurrentEditor(prevCtx);
}

void FactoryNodeEditor::selectNodes(const std::vector<uint64_t>& nodeIds, bool append) {
    if (!m_context || !m_graph) return;
    ed::EditorContext* prevCtx = ed::GetCurrentEditor();
    ed::SetCurrentEditor(m_context);
    if (!append) {
        ed::ClearSelection();
    }
    for (uint64_t nid : nodeIds) {
        if (m_graph->getNode(nid) != nullptr) {
            ed::SelectNode(IdUtils::toNodeId(nid), /*append=*/true);
        }
    }
    syncSelectionCache();
    ed::SetCurrentEditor(prevCtx);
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
    m_staggerDirty = true;
    float maxAbsCoord = 0.0f;

    std::vector<NodeQuadtreeData> items;
    items.reserve(m_graph->getNodes().size());

    // Add all nodes to quadtree with finite coordinate checks
    for (const auto &node : m_graph->getNodes()) {
        ImVec2 nodePos(node.position.x, node.position.y);
        if (!std::isfinite(nodePos.x) || !std::isfinite(nodePos.y) ||
            std::abs(nodePos.x) >= kMaxCanvasCoord || std::abs(nodePos.y) >= kMaxCanvasCoord) {
            nodePos = ImVec2(0.0f, 0.0f);
            m_graph->setNodePosition(node.id, Vec2{0.0f, 0.0f});
        }
        const ImVec2 nodeSize = resolveNodeSizeForBounds(node, *m_graph);
        maxAbsCoord = std::max({maxAbsCoord,
                                std::abs(nodePos.x),
                                std::abs(nodePos.y),
                                std::abs(nodePos.x + nodeSize.x),
                                std::abs(nodePos.y + nodeSize.y)});
        items.emplace_back(node.id, nodePos, nodeSize);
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
}

std::vector<NodeQuadtreeData> FactoryNodeEditor::getVisibleNodes(const ImVec2& viewMin, const ImVec2& viewMax) {
    if (!m_nodeQuadtree) {
        return {};
    }

    if (!std::isfinite(viewMin.x) || !std::isfinite(viewMin.y) ||
        !std::isfinite(viewMax.x) || !std::isfinite(viewMax.y)) {
        return {};
    }

    // Add some padding to the view to catch nodes that are partially visible
    const float padding = 100.0f;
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

gamedata::EvaluatedParamUi FactoryNodeEditor::resolveEffectiveParamUi(
    const GameData& gameData,
    const gamedata::NodeEval* eval,
    const gamedata::ParameterDef& pdef) {
    if (eval) {
        if (auto it = eval->param_ui.find(pdef.id); it != eval->param_ui.end()) {
            return it->second;
        }
    }
    gamedata::EvaluatedParamUi fallback;
    bool hasEvalVisible = false;
    if (eval) {
        if (auto vit = eval->param_visible.find(pdef.id); vit != eval->param_visible.end()) {
            fallback.visible = vit->second;
            hasEvalVisible = true;
        }
    }
    if (!hasEvalVisible && pdef.visible_if.is_present && pdef.visible_if.is_literal) {
        fallback.visible = pdef.visible_if.literal_value;
    }
    if (pdef.min.is_present && pdef.min.is_literal) {
        fallback.has_min = true;
        fallback.min_val = pdef.min.literal_value;
    }
    if (pdef.max.is_present && pdef.max.is_literal) {
        fallback.has_max = true;
        fallback.max_val = pdef.max.literal_value;
    }
    if (pdef.type == gamedata::ParameterType::Int) {
        if (fallback.has_min) fallback.min_val = std::ceil(fallback.min_val - 1e-9);
        if (fallback.has_max) fallback.max_val = std::floor(fallback.max_val + 1e-9);
    }
    if (fallback.has_min && fallback.has_max && fallback.min_val > fallback.max_val) {
        fallback.has_min = false;
        fallback.has_max = false;
        fallback.min_val = 0.0;
        fallback.max_val = 0.0;
    }
    if (pdef.type == gamedata::ParameterType::Slots && pdef.count.is_literal) {
        int64_t c = std::llround(pdef.count.literal_value);
        fallback.slot_count = static_cast<size_t>(std::clamp<int64_t>(c, 0, 64));
    }
    const bool allowAllByLiteral = !pdef.allowed_if.is_present ||
        (pdef.allowed_if.is_literal && pdef.allowed_if.literal_value);
    if (allowAllByLiteral) {
        if (pdef.type == gamedata::ParameterType::Enum || pdef.type == gamedata::ParameterType::Slots) {
            if (const auto* os = gameData.findOptionSet(pdef.option_set)) {
                for (const auto& opt : os->options) {
                    fallback.allowed_options.push_back(opt.key);
                }
            }
        } else if (pdef.type == gamedata::ParameterType::ResourceChoice) {
            fallback.allowed_resources = pdef.candidate_resources;
        }
    }
    return fallback;
}

gamedata::EvaluatedParamUi FactoryNodeEditor::resolveEffectiveGlobalUi(
    const GameData& gameData,
    const gamedata::ResolvedGlobals& resolvedGlobals,
    const gamedata::ParameterDef& gdef) {
    if (auto it = resolvedGlobals.param_ui.find(gdef.id); it != resolvedGlobals.param_ui.end()) {
        return it->second;
    }
    gamedata::EvaluatedParamUi fallback = resolveEffectiveParamUi(gameData, nullptr, gdef);
    if (auto vit = resolvedGlobals.visible.find(gdef.id); vit != resolvedGlobals.visible.end()) {
        fallback.visible = vit->second;
    }
    return fallback;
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

void FactoryNodeEditor::drawNodes() {
    auto* detailContext = reinterpret_cast<ax::NodeEditor::Detail::EditorContext*>(m_context);

    ImVec2 screenMin = m_windowPos;
    ImVec2 screenMax = m_windowPos + m_windowSize;
    ImVec2 s2cMin = ed::ScreenToCanvas(screenMin);
    ImVec2 s2cMax = ed::ScreenToCanvas(screenMax);

    // Get the visible canvas area directly from node editor context if available
    ImVec2 canvasMin = s2cMin;
    ImVec2 canvasMax = s2cMax;
    if (detailContext) {
        ImRect vr = detailContext->GetViewRect();
        canvasMin = vr.Min;
        canvasMax = vr.Max;
    }
    if (canvasMin.x > canvasMax.x) std::swap(canvasMin.x, canvasMax.x);
    if (canvasMin.y > canvasMax.y) std::swap(canvasMin.y, canvasMax.y);

    // Get visible nodes from quadtree
    auto visibleNodes = getVisibleNodes(canvasMin, canvasMax);

    // Build set of visible node ids
    std::unordered_set<uint64_t> visibleNodeIds;
    visibleNodeIds.reserve(visibleNodes.size());
    for (const auto &nd : visibleNodes) visibleNodeIds.insert(nd.nodeId);

    // Keep dragged nodes (and endpoints of an actively dragged waypoint link) visible mid-drag
    if (detailContext && detailContext->GetDragAction().m_IsActive) {
        for (auto* obj : detailContext->GetDragAction().m_Objects) {
            if (auto* draggedNode = obj ? obj->AsNode() : nullptr) {
                visibleNodeIds.insert(IdUtils::fromNodeId(draggedNode->m_ID));
            }
        }
        if (detailContext->GetDragAction().IsDraggingWaypoint()) {
            const uint64_t draggedConnId = IdUtils::fromLinkId(detailContext->GetDragAction().m_DraggedWaypoint.Link);
            if (const Connection* draggedConn = m_graph->getConnection(draggedConnId)) {
                if (const Port* fp = m_graph->getPort(draggedConn->from_port)) {
                    visibleNodeIds.insert(fp->node_id);
                }
                if (const Port* tp = m_graph->getPort(draggedConn->to_port)) {
                    visibleNodeIds.insert(tp->node_id);
                }
            }
        }
    }

    // Keep node hosting the active connection creation pin visible so connection drag isn't aborted
    if (detailContext) {
        auto& itemCreator = detailContext->GetItemCreator();
        if (itemCreator.m_IsActive) {
            ax::NodeEditor::Detail::Pin* activePin = itemCreator.m_DraggedPin ? itemCreator.m_DraggedPin : itemCreator.m_LinkStart;
            if (activePin) {
                if (activePin->m_Node) {
                    visibleNodeIds.insert(IdUtils::fromNodeId(activePin->m_Node->m_ID));
                }
                auto port = m_graph->getPort(IdUtils::fromPinId(activePin->m_ID));
                if (port) {
                    visibleNodeIds.insert(port->node_id);
                }
            }
        }
    }
    if (m_selectedPortId != static_cast<uint64_t>(-1)) {
        auto port = m_graph->getPort(m_selectedPortId);
        if (port) {
            visibleNodeIds.insert(port->node_id);
        }
    }
    // Keep node owning an active parameter edit alive so offscreen pan/zoom does not strand the edit.
    if (m_activeParamEdit.active && !m_activeParamEdit.isGlobal) {
        if (m_graph->getNode(m_activeParamEdit.nodeId)) {
            visibleNodeIds.insert(m_activeParamEdit.nodeId);
        } else {
            m_activeParamEdit = ActiveParamEdit{};
        }
    }

    std::unordered_set<uint64_t> nodesToRegister = visibleNodeIds;

    // Iterate only through the visible nodes to register their connection partners
    for (uint64_t nodeId : visibleNodeIds) {
        auto node = m_graph->getNode(nodeId);
        if (!node) continue;

        // Check input ports
        for (uint64_t portId : node->input_ports) {
            for (const auto& conn : m_graph->getConnectionsForPort(portId)) {
                // Check if the connection is incoming or outgoing to determine the remote node
                if (conn->to_port == portId) {
                    auto fromPort = m_graph->getPort(conn->from_port);
                    if (fromPort) {
                        nodesToRegister.insert(fromPort->node_id);
                    } else {
                        LOG(WARNING) << "Input port " << portId << " of node " << nodeId << " has no valid connection.";
                    }
                }
            }
        }

        // Check output ports
        for (uint64_t portId : node->output_ports) {
            for (const auto& conn : m_graph->getConnectionsForPort(portId)) {
                // Check if the connection is incoming or outgoing to determine the remote node
                if (conn->from_port == portId) {
                    auto toPort = m_graph->getPort(conn->to_port);
                    if (toPort) {
                        nodesToRegister.insert(toPort->node_id);
                    } else {
                        LOG(WARNING) << "Output port " << portId << " of node " << nodeId << " has no valid connection.";
                    }
                }
            }
        }
    }

    // For any connections crossing the viewport where neither node is on screen,
    // ensure both endpoints are registered so the wire is rendered by imgui-node-editor
    for (const auto& conn : m_graph->getConnections()) {
        auto fromPort = m_graph->getPort(conn.from_port);
        auto toPort = m_graph->getPort(conn.to_port);
        if (!fromPort || !toPort) continue;

        uint64_t nodeAId = fromPort->node_id;
        uint64_t nodeBId = toPort->node_id;

        if (nodesToRegister.contains(nodeAId) && nodesToRegister.contains(nodeBId)) {
            continue;
        }

        const Node* nodeA = m_graph->getNode(nodeAId);
        const Node* nodeB = m_graph->getNode(nodeBId);
        if (!nodeA || !nodeB) continue;

        const ImVec2 posA(nodeA->position.x, nodeA->position.y);
        const ImVec2 posB(nodeB->position.x, nodeB->position.y);

        if (!std::isfinite(posA.x) || !std::isfinite(posA.y) ||
            !std::isfinite(posB.x) || !std::isfinite(posB.y)) {
            continue;
        }

        const ImVec2 sizeA = resolveNodeSizeForBounds(*nodeA, *m_graph);
        const ImVec2 sizeB = resolveNodeSizeForBounds(*nodeB, *m_graph);

        ImVec2 centerA(posA.x + sizeA.x * 0.5f, posA.y + sizeA.y * 0.5f);
        ImVec2 centerB(posB.x + sizeB.x * 0.5f, posB.y + sizeB.y * 0.5f);

        const float wirePadding = std::max({sizeA.x * 0.5f + 150.0f, sizeB.x * 0.5f + 150.0f, 300.0f});
        ImVec2 paddedBoxMin(canvasMin.x - wirePadding, canvasMin.y - wirePadding);
        ImVec2 paddedBoxMax(canvasMax.x + wirePadding, canvasMax.y + wirePadding);

        bool wireCrossesView = false;
        if (conn.waypoints.empty()) {
            wireCrossesView = segmentIntersectsAABB(centerA, centerB, paddedBoxMin, paddedBoxMax);
        } else {
            ImVec2 prevPt = centerA;
            for (const Vec2& wp : conn.waypoints) {
                if (!wp.isFinite()) continue;
                ImVec2 curPt(wp.x, wp.y);
                if (segmentIntersectsAABB(prevPt, curPt, paddedBoxMin, paddedBoxMax)) {
                    wireCrossesView = true;
                    break;
                }
                prevPt = curPt;
            }
            if (!wireCrossesView && segmentIntersectsAABB(prevPt, centerB, paddedBoxMin, paddedBoxMax)) {
                wireCrossesView = true;
            }
        }
        if (wireCrossesView) {
            nodesToRegister.insert(nodeAId);
            nodesToRegister.insert(nodeBId);
        }
    }

    m_debugInfo.visibleNodes = static_cast<int>(nodesToRegister.size());

    std::string deferredTooltip;
    m_suppressNodeContextMenuThisFrame = false;
    // Draw only visible nodes
    for (const auto& nodeData : nodesToRegister) {
        auto node = m_graph->getNode(nodeData);
        if (!node) continue;

        const auto& gameDataRef = m_graph->getGameData();
        const gamedata::NodeEval* nodeEval = m_graph->getNodeEval(node->id);
        const gamedata::NodeMetricsResult* nodeMetrics = m_solver->getNodeMetrics(node->id);
        const Recipe* recipePtr = gameDataRef.findRecipe(node->selected_recipe_key);
        const gamedata::Profile* profilePtr = findNodeProfile(gameDataRef, *node);

        gamedata::EvalStatus evalStatus = nodeEval ? nodeEval->status : gamedata::EvalStatus::OK;
        if (node->is_unresolved) {
            evalStatus = gamedata::EvalStatus::ERROR;
        }
        bool pushedStatusBorder = (evalStatus != gamedata::EvalStatus::OK);

        ed::NodeId nodeId = IdUtils::toNodeId(node->id);
        int pushedEdColors = 0;
        bool pushedMutedAlpha = false;
        if (node->muted) {
            ImVec4 bgCol = ed::GetStyle().Colors[ed::StyleColor_NodeBg];
            bgCol.w *= 0.45f;
            ed::PushStyleColor(ed::StyleColor_NodeBg, bgCol);
            ++pushedEdColors;
            if (pushedStatusBorder) {
                ed::PushStyleColor(ed::StyleColor_NodeBorder, evalStatusColor(evalStatus));
            } else {
                const bool isDark = SettingsManager::instance().getSettings().themeName == "Dark";
                ed::PushStyleColor(ed::StyleColor_NodeBorder,
                                   isDark ? ImVec4(0.45f, 0.45f, 0.48f, 0.70f)
                                          : ImVec4(0.55f, 0.55f, 0.58f, 0.70f));
            }
            ++pushedEdColors;
            ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * 0.55f);
            pushedMutedAlpha = true;
        } else if (pushedStatusBorder) {
            ed::PushStyleColor(ed::StyleColor_NodeBorder, evalStatusColor(evalStatus));
            ++pushedEdColors;
        }
        ed::BeginNode(nodeId, ImVec2(node->position.x, node->position.y));
        std::string nodeDeferredTip;

        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(0,0));
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(2,0));

        // --- PRE-CALC: count visible ports and heights ----
        ImGuiStyle &style = ImGui::GetStyle();
        float font_h = ImGui::GetFontSize();                // text height
        float port_img_h = font_h;                          // the image height for pins
        float port_line_h = std::max(port_img_h, font_h);  // effective per-pin height
        float spacing_y = style.ItemSpacing.y;             // vertical spacing between items

        // Count only active visible ports
        const auto& gameData = m_graph->getGameData();
        int visible_inputs = 0, visible_outputs = 0;
        for (uint64_t portId : node->input_ports) {
            Port *p = m_graph->getPort(portId);
            if (p && p->active && !p->resource_key.empty() && gameData.findResource(p->resource_key) != nullptr) ++visible_inputs;
        }
        for (uint64_t portId : node->output_ports) {
            Port *p = m_graph->getPort(portId);
            if (p && p->active && !p->resource_key.empty() && gameData.findResource(p->resource_key) != nullptr) ++visible_outputs;
        }

        // Heights of each column
        float inputs_h = (visible_inputs > 0) ? (visible_inputs * port_line_h + (visible_inputs - 1) * spacing_y) : 0.0f;
        float outputs_h = (visible_outputs > 0) ? (visible_outputs * port_line_h + (visible_outputs - 1) * spacing_y) : 0.0f;
        float machine_h = port_img_h * 2; // the machine image height
        // Node height = tallest column
        float node_h = std::max(machine_h, std::max(inputs_h, outputs_h));

        // Offsets to vertically center each column within node_h
        float inputs_offset = (node_h - inputs_h) * 0.5f;
        float machine_offset = (node_h - machine_h) * 0.5f;
        float outputs_offset = (node_h - outputs_h) * 0.5f;

        // --- LEFT (inputs) ---
        ImGui::BeginGroup();
        // add vertical offset to center inputs column
        if (inputs_offset > 0.0f) ImGui::Dummy(ImVec2(0, inputs_offset));

        if (visible_inputs > 0) {
            ImGui::BeginGroup();
            for (uint64_t port : node->input_ports) {
                Port *p = m_graph->getPort(port);
                if (!p || !p->active || p->resource_key.empty()) continue;

                const Resource* resPtr = gameData.findResource(p->resource_key);
                if (!resPtr) continue;
                const Resource& res = *resPtr;
                ed::BeginPin(IdUtils::toPinId(p->id), ed::PinKind::Input);
                ImVec2 iconPos = ImGui::GetCursorScreenPos();
                ImVec2 iconSize(port_img_h, port_img_h);
                if (m_graph->getConnectionsForPort(p->id).empty()) {
                    bool isDark = SettingsManager::instance().getSettings().themeName == "Dark";
                    ImU32 bgColor = isDark ? IM_COL32(190, 70, 70, 200)
                                           : IM_COL32(235, 180, 180, 255);

                    ImGui::GetWindowDrawList()->AddRectFilled(iconPos, ImVec2(iconPos.x + iconSize.x, iconPos.y + iconSize.y), bgColor, 0.0f);
                }
                ImGui::Image(
                    IconCache::instance().getResourceIcon(m_iconPackageId, res),
                    ImVec2(port_img_h, port_img_h));
                if (m_solver->isGoalBottlenecked(p->id)) {
                    ImGui::GetWindowDrawList()->AddRect(
                        iconPos, ImVec2(iconPos.x + iconSize.x, iconPos.y + iconSize.y),
                        IM_COL32(235, 80, 40, 255), 0.0f, 0, 2.0f);
                }
                ImGui::SameLine();
                if (ImGui::IsItemHovered()) {
                    deferredTooltip = buildPinTooltipText(*p, res, false);
                }
                const std::string rateText = formatPinRateText(*p);
                {
                    ScopedFont mathFontScope(FontRegistry::resolveMathFont());
                    if (!p->constraint_expr_error.empty()) {
                        ImGui::TextColored(ImVec4(0.95f, 0.30f, 0.30f, 1.0f), "%s", rateText.c_str());
                    } else if (m_solver->isGoalBottlenecked(p->id)) {
                        ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.2f, 1.0f), "%s", rateText.c_str());
                    } else {
                        ImGui::Text("%s", rateText.c_str());
                    }
                }
                if (SettingsManager::instance().getSettings().showResourceNames) {
                    ImGui::Text("%s", res.name.c_str());
                }
                ed::PinPivotAlignment(ImVec2{0.0f, 0.5f});
                ed::EndPin();
            }
            ImGui::EndGroup();
        }
        ImGui::EndGroup();

        ImGui::SameLine();

        // --- MIDDLE (machine, body metrics, body parameters) ---
        bool hasBodyParams = false;
        if (profilePtr) {
            for (const auto& pid : profilePtr->params) {
                const auto* pdef = gameData.findParameter(pid);
                if (!pdef || pdef->ui.placement != gamedata::UiPlacement::Body) continue;
                if (resolveEffectiveParamUi(gameData, nodeEval, *pdef).visible) {
                    hasBodyParams = true;
                    break;
                }
            }
        }
        bool hasBodyMetrics = false;
        if (nodeMetrics && evalStatus != gamedata::EvalStatus::BLOCKED && evalStatus != gamedata::EvalStatus::ERROR) {
            for (const auto& mdef : gameData.metrics) {
                if (!metricHasDisplayLocation(mdef, gamedata::MetricDisplayLocation::Body)) continue;
                const auto* nm = nodeMetrics->findMetric(mdef.id);
                if (nm && nm->enabled) {
                    hasBodyMetrics = true;
                    break;
                }
            }
        }
        bool hasMiddleExtras = hasBodyParams || hasBodyMetrics ||
                               node->muted ||
                               (evalStatus != gamedata::EvalStatus::OK) ||
                               (recipePtr && !recipePtr->setup.empty());

        ImGui::BeginGroup();
        if (!hasMiddleExtras && machine_offset > 0.0f) {
            ImGui::Dummy(ImVec2(0, machine_offset));
        }
        const float middleWidth = hasBodyParams ? std::max(machine_h, 128.0f) : machine_h;
        float groupStartX = ImGui::GetCursorPosX();

        const Machine* machPtr = gameData.findMachine(node->machine_key);
        if (machPtr) {
            if (middleWidth > machine_h) {
                ImGui::SetCursorPosX(groupStartX + (middleWidth - machine_h) * 0.5f);
            }
            ImGui::Image(
                IconCache::instance().getMachineIcon(m_iconPackageId, *machPtr),
                ImVec2(machine_h, machine_h));
            if (deferredTooltip.empty() && nodeDeferredTip.empty() && ImGui::IsItemHovered()) {
                nodeDeferredTip = buildNodeTooltipText(*node, nodeEval, nodeMetrics);
            }
        } else {
            if (middleWidth > 48.0f) {
                ImGui::SetCursorPosX(groupStartX + (middleWidth - 48.0f) * 0.5f);
            }
            ImGui::Dummy(ImVec2(48, machine_h));
        }

        const std::string machineCountStr = formatNodeMachineCountText(*node);
        ImVec2 countMin(0.0f, 0.0f);
        ImVec2 countMax(0.0f, 0.0f);
        bool machineCountHovered = false;
        {
            ScopedFont mathFontScope(FontRegistry::resolveMathFont());
            float textWidth = ImGui::CalcTextSize(machineCountStr.c_str()).x;
            ImGui::SetCursorPosX(groupStartX + (middleWidth - textWidth) * 0.5f);
            if (!node->machine_constraint_error.empty()) {
                ImGui::TextColored(ImVec4(0.95f, 0.30f, 0.30f, 1.0f), "%s", machineCountStr.c_str());
            } else if (m_solver->isNodeGoalBottlenecked(node->id)) {
                ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.2f, 1.0f), "%s", machineCountStr.c_str());
            } else {
                ImGui::TextUnformatted(machineCountStr.c_str());
            }
            countMin = ImGui::GetItemRectMin();
            countMax = ImGui::GetItemRectMax();
            machineCountHovered = ImGui::IsItemHovered();
        }
        if (machineCountHovered) {
            ImGui::GetWindowDrawList()->AddLine(
                ImVec2(countMin.x, countMax.y), ImVec2(countMax.x, countMax.y),
                ImGui::GetColorU32(ImGuiCol_TextDisabled), 1.0f);
            const bool isDraggingNode = detailContext && detailContext->GetDragAction().m_IsActive;
            const bool rightClicked = ImGui::IsMouseClicked(ImGuiMouseButton_Right);
            const bool dblClicked = ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
            const bool cleanLeftClick = !isDraggingNode &&
                !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId) &&
                ImGui::IsMouseReleased(ImGuiMouseButton_Left) &&
                !ImGui::IsMouseDragPastThreshold(ImGuiMouseButton_Left);
            if (rightClicked || dblClicked || cleanLeftClick) {
                openMachineConstraintPopover(node->id, ed::CanvasToScreen(ImVec2(countMin.x, countMax.y + 4.0f)));
                if (rightClicked) {
                    m_suppressNodeContextMenuThisFrame = true;
                }
            }
            if (deferredTooltip.empty() && nodeDeferredTip.empty()) {
                nodeDeferredTip = buildNodeTooltipText(*node, nodeEval, nodeMetrics);
            }
        }

        if (node->muted) {
            const char* mutedStr = "[MUTED]";
            float mutedW = ImGui::CalcTextSize(mutedStr).x;
            ImGui::SetCursorPosX(groupStartX + std::max(0.0f, (middleWidth - mutedW) * 0.5f));
            ImGui::TextDisabled("%s", mutedStr);
            if (deferredTooltip.empty() && nodeDeferredTip.empty() && ImGui::IsItemHovered()) {
                nodeDeferredTip = buildNodeTooltipText(*node, nodeEval, nodeMetrics);
            }
        }

        if (evalStatus != gamedata::EvalStatus::OK) {
            const char* statusStr = node->is_unresolved ? "[UNRESOLVED]" :
                                    (evalStatus == gamedata::EvalStatus::BLOCKED ? "[BLOCKED]" :
                                     (evalStatus == gamedata::EvalStatus::ERROR ? "[ERROR]" : "[WARN]"));
            float statusW = ImGui::CalcTextSize(statusStr).x;
            ImGui::SetCursorPosX(groupStartX + std::max(0.0f, (middleWidth - statusW) * 0.5f));
            ImGui::TextColored(evalStatusColor(evalStatus), "%s", statusStr);
            if (deferredTooltip.empty() && nodeDeferredTip.empty() && ImGui::IsItemHovered()) {
                nodeDeferredTip = buildNodeTooltipText(*node, nodeEval, nodeMetrics);
            }
        }

        if (recipePtr && !recipePtr->setup.empty()) {
            for (const auto& item : recipePtr->setup) {
                std::string setupStr = getResourceDisplayName(gameData, item.resource) +
                    " x" + formatDoubleScalar("%.4g", item.amount);
                ImGui::SetCursorPosX(groupStartX);
                ImGui::TextDisabled("%s", setupStr.c_str());
            }
        }

        if (hasBodyMetrics) {
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4, 2));
            for (const auto& mdef : gameData.metrics) {
                if (!metricHasDisplayLocation(mdef, gamedata::MetricDisplayLocation::Body)) continue;
                const auto* nm = nodeMetrics->findMetric(mdef.id);
                if (!nm || !nm->enabled) continue;
                std::string mLabel = mdef.label.empty() ? mdef.id : mdef.label;
                ImGui::SetCursorPosX(groupStartX);
                if (nm->status == gamedata::EvalStatus::ERROR) {
                    ImGui::TextColored(evalStatusColor(gamedata::EvalStatus::ERROR),
                                       "%s: Error", mLabel.c_str());
                    if (deferredTooltip.empty() && nodeDeferredTip.empty() && ImGui::IsItemHovered()) {
                        nodeDeferredTip = !nm->error_message.empty()
                            ? nm->error_message
                            : buildNodeTooltipText(*node, nodeEval, nodeMetrics);
                    }
                } else {
                    std::string valStr = formatMetricValueString(mdef, nm->value, *m_graph);
                    ImGui::Text("%s: ", mLabel.c_str());
                    bool rowHovered = ImGui::IsItemHovered();
                    ImGui::SameLine(0.0f, 0.0f);
                    {
                        ScopedFont mathFontScope(FontRegistry::resolveMathFont());
                        ImGui::TextUnformatted(valStr.c_str());
                    }
                    rowHovered |= ImGui::IsItemHovered();
                    if (deferredTooltip.empty() && nodeDeferredTip.empty() && rowHovered) {
                        nodeDeferredTip = buildNodeTooltipText(*node, nodeEval, nodeMetrics);
                    }
                }
            }
            ImGui::PopStyleVar();
        }

        if (hasBodyParams) {
            char nidBuf[32];
            snprintf(nidBuf, sizeof(nidBuf), "##nbody_%" PRIu64, node->id);
            ImGui::PushID(nidBuf);
            ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4, 2));
            ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(4, 3));
            ImGui::Dummy(ImVec2(0, 2));
            ImGui::SetCursorPosX(groupStartX);
            std::string* tipTarget = (deferredTooltip.empty() && nodeDeferredTip.empty()) ? &nodeDeferredTip : nullptr;
            drawNodeParameters(node->id, /*onlyBodyPlacement=*/true, /*inNodeBody=*/true,
                               middleWidth, tipTarget);
            ImGui::PopStyleVar(2);
            ImGui::PopID();

            // Parameter edits or live commands inside drawNodeParameters can re-evaluate and re-solve,
            // invalidating cached NodeEval / NodeMetricsResult pointers.
            node = m_graph->getNode(nodeData);
            nodeEval = m_graph->getNodeEval(nodeData);
            nodeMetrics = m_solver->getNodeMetrics(nodeData);
        }
        ImGui::EndGroup();

        ImGui::SameLine();

        // --- RIGHT (outputs) ---
        ImGui::BeginGroup();
        if (outputs_offset > 0.0f) ImGui::Dummy(ImVec2(0, outputs_offset));

        if (visible_outputs > 0) {
            ImGui::BeginGroup();
            for (uint64_t port : node->output_ports) {
                Port *p = m_graph->getPort(port);
                if (!p || !p->active || p->resource_key.empty()) continue;

                const Resource* resPtr = gameData.findResource(p->resource_key);
                if (!resPtr) continue;
                const Resource& res = *resPtr;
                ed::BeginPin(IdUtils::toPinId(p->id), ed::PinKind::Output);
                const std::string rateText = formatPinRateText(*p);
                {
                    ScopedFont mathFontScope(FontRegistry::resolveMathFont());
                    if (!p->constraint_expr_error.empty()) {
                        ImGui::TextColored(ImVec4(0.95f, 0.30f, 0.30f, 1.0f), "%s", rateText.c_str());
                    } else if (m_solver->isGoalBottlenecked(p->id)) {
                        ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.2f, 1.0f), "%s", rateText.c_str());
                    } else {
                        ImGui::Text("%s", rateText.c_str());
                    }
                }
                ImGui::SameLine();
                bool has_excess = p->excess_rate > 1e-4;
                bool is_unconnected = m_graph->getConnectionsForPort(p->id).empty();
                ImVec2 iconPos = ImGui::GetCursorScreenPos();
                ImVec2 iconSize(port_img_h, port_img_h);
                if (has_excess || is_unconnected) {
                    bool isDark = SettingsManager::instance().getSettings().themeName == "Dark";
                    ImU32 bgColor;
                    if (has_excess) {
                        bgColor = isDark ? IM_COL32(210, 140, 50, 200) : IM_COL32(245, 190, 100, 255); // Orange
                    } else {
                        bgColor = isDark ? IM_COL32(70, 190, 70, 200) : IM_COL32(180, 235, 180, 255); // Green
                    }

                    ImGui::GetWindowDrawList()->AddRectFilled(iconPos, ImVec2(iconPos.x + iconSize.x, iconPos.y + iconSize.y), bgColor, 0.0f);
                }
                ImGui::Image(
                    IconCache::instance().getResourceIcon(m_iconPackageId, res),
                    ImVec2(port_img_h, port_img_h));
                if (m_solver->isGoalBottlenecked(p->id)) {
                    ImGui::GetWindowDrawList()->AddRect(
                        iconPos, ImVec2(iconPos.x + iconSize.x, iconPos.y + iconSize.y),
                        IM_COL32(235, 80, 40, 255), 0.0f, 0, 2.0f);
                }
                if (ImGui::IsItemHovered()) {
                    deferredTooltip = buildPinTooltipText(*p, res, has_excess);
                }
                if (SettingsManager::instance().getSettings().showResourceNames) {
                    ImGui::Text("%s", res.name.c_str());
                }
                ed::PinPivotAlignment(ImVec2{1.0f, 0.5f});
                ed::EndPin();
            }
            ImGui::EndGroup();
        }
        ImGui::EndGroup();

        ImGui::PopStyleVar(2);
        ImVec2 measuredSize(0.0f, 0.0f);
        ed::EndNode(&measuredSize);
        if (std::isfinite(measuredSize.x) && std::isfinite(measuredSize.y) &&
            measuredSize.x > 0.0f && measuredSize.y > 0.0f) {
            if (Node* curNode = m_graph->getNode(nodeData)) {
                const Vec2 newSize{measuredSize.x, measuredSize.y};
                if (std::abs(curNode->size.x - newSize.x) > 0.5f ||
                    std::abs(curNode->size.y - newSize.y) > 0.5f) {
                    curNode->size = newSize;
                    m_quadtreeNeedsRebuild = true;
                }
            }
        }
        if (pushedMutedAlpha) {
            ImGui::PopStyleVar();
        }
        if (pushedEdColors > 0) {
            ed::PopStyleColor(pushedEdColors);
        }
        if (deferredTooltip.empty()) {
            if (!nodeDeferredTip.empty()) {
                deferredTooltip = std::move(nodeDeferredTip);
            } else if (ed::GetHoveredNode() == nodeId && !m_activeParamEdit.active && !ImGui::IsAnyItemActive()) {
                deferredTooltip = buildNodeTooltipText(*node, nodeEval, nodeMetrics);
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

    if (!deferredTooltip.empty()) {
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
    const uint64_t topoGen = m_graph ? m_graph->getTopologyGen() : 0;
    if (!m_staggerDirty && m_staggerCacheTopologyGen == topoGen) {
        return;
    }

    m_cachedConnectionStagger.clear();
    if (!m_graph) {
        m_staggerCacheTopologyGen = topoGen;
        m_staggerDirty = false;
        return;
    }

    const auto& conns = m_graph->getConnections();
    if (conns.empty()) {
        m_staggerCacheTopologyGen = topoGen;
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

    std::vector<LinkTopologyEntry> entries;
    entries.reserve(conns.size());
    for (const auto& c : conns) {
        const Port* fp = m_graph->getPort(c.from_port);
        const Port* tp = m_graph->getPort(c.to_port);
        const Node* fn = fp ? m_graph->getNode(fp->node_id) : nullptr;
        const Node* tn = tp ? m_graph->getNode(tp->node_id) : nullptr;
        LinkTopologyEntry e;
        e.connectionId = c.id;
        e.fromPortId = c.from_port;
        e.toPortId = c.to_port;
        e.fromNodeId = fn ? fn->id : 0;
        e.toNodeId = tn ? tn->id : 0;
        e.fromNodeY = fn ? fn->position.y : 0.0f;
        e.toNodeY = tn ? tn->position.y : 0.0f;
        e.fromPortOrder = portOrderInNode(fn, c.from_port, false);
        e.toPortOrder = portOrderInNode(tn, c.to_port, true);
        entries.push_back(e);
    }

    const std::vector<size_t> indices = wire_geom::computeLinkStaggerIndices(entries);
    m_cachedConnectionStagger.reserve(conns.size());
    for (size_t i = 0; i < conns.size(); ++i) {
        m_cachedConnectionStagger[conns[i].id] = indices[i];
    }

    m_staggerCacheTopologyGen = topoGen;
    m_staggerDirty = false;
}

void FactoryNodeEditor::drawConnections() {
    ensureConnectionStaggerFresh();

    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    auto& edStyle = ed::GetStyle();
    edStyle.LinkLabelFont = FontRegistry::resolveMathFont();
    edStyle.LinkLabelFontSize = std::max(10.0f, ImGui::GetFontSize() * 0.80f);

    std::vector<ImVec2> wpBuf;
    for (const auto& c : m_graph->getConnections()) {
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
            if (m_pendingSelectWaypoint.has_value() && m_pendingSelectWaypoint->first == c.id) {
                ed::SelectLink(linkId, /*append=*/false);
                ed::SelectWaypoint(linkId, m_pendingSelectWaypoint->second);
                m_pendingSelectWaypoint.reset();
            }
        }
    }
    m_pendingSelectWaypoint.reset();
}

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
    // --- Handle new links being created interactively ---
    if (ed::BeginCreate()) {
        ed::PinId start, end;
        if (ed::QueryNewLink(&start, &end)) {
            uint64_t startId = IdUtils::fromPinId(start);
            uint64_t endId = IdUtils::fromPinId(end);

            m_selectedPortId = startId;

            if (m_graph->isInputPort(startId)) {
                std::swap(startId, endId); // Ensure start is always output
            }

            // ask the graph if the connection is valid (it knows which is input/output)
            if (!m_graph->isValidConnection(startId, endId)) {
                ed::RejectNewItem(ImColor(255, 128, 128), 1.0f); // Reject with red color
            } else {
                const bool connectionExists = m_graph->connectionExists(startId, endId);
                const ImColor color = connectionExists ? ImColor(255,128,128) : ImColor(128,255,128);

                if (ed::AcceptNewItem(color, 1.0f)) {
                    if (connectionExists) {
                        executeCommand(std::make_unique<RemoveConnectionCommand>(startId, endId));
                    } else {
                        executeCommand(std::make_unique<AddConnectionCommand>(startId, endId));
                    }
                } else {
                    if (connectionExists) {
                        showLabel("- Remove Link", ImColor(32, 45, 32, 180)); // Show label for removing link
                    } else {
                        showLabel("+ Create Link", ImColor(32, 45, 32, 180)); // Show label for creating link
                    }
                }
            }
        }
        if (ed::QueryNewNode(&start)) {
            m_selectedPortId = IdUtils::fromPinId(start);
            showLabel("Create Node", ImColor(32, 45, 32, 180)); // Show label for creating node
            if (ed::AcceptNewItem(ImColor(255, 255, 255), 0.7f)) {
                ed::Suspend();
                m_recipePicker.contextDismissed = false;
                ImGui::OpenPopup("Create new node");
                m_storedPopupPosition = ImGui::GetMousePos();
                ed::Resume();
            }
        }

    }
    ed::EndCreate();

    if (ed::BeginDelete()) {
        // Collect all deletions first
        std::vector<uint64_t> nodesToDelete;
        std::vector<uint64_t> linksToDelete;

        ed::NodeId nodeId = 0;
        while (ed::QueryDeletedNode(&nodeId)) {
            if (ed::AcceptDeletedItem()) {
                nodesToDelete.push_back(IdUtils::fromNodeId(nodeId));
            }
        }

        ed::LinkId linkId = 0;
        while (ed::QueryDeletedLink(&linkId)) {
            if (ed::AcceptDeletedItem()) {
                linksToDelete.push_back(IdUtils::fromLinkId(linkId));
            }
        }

        auto cmd = std::make_unique<CompositeCommand>("Delete operation");
        for (uint64_t id : linksToDelete) {
            auto connection = m_graph->getConnection(id);
            if (connection != nullptr) {
                cmd->addCommand(std::make_unique<RemoveConnectionCommand>(connection->from_port, connection->to_port));
            }
        }

        for (uint64_t id : nodesToDelete) {
            cmd->addCommand(std::make_unique<RemoveNodeCommand>(id));
        }

        executeCommand(std::move(cmd));
    }
    ed::EndDelete();
}

void FactoryNodeEditor::handleContextMenus() {
    ed::Suspend();
    if (m_suppressNodeContextMenuThisFrame) {
        ed::NodeId ignoredNodeId = 0;
        (void)ed::ShowNodeContextMenu(&ignoredNodeId);
        m_suppressNodeContextMenuThisFrame = false;
    } else if (ed::ShowNodeContextMenu(&m_contextNodeId)) {
        commitActiveParamEdit();
        ImGui::OpenPopup("Node Context Menu");
        m_isNodeContextMenuInitialized = false;
    }
    ed::PinId clickedPinId = 0;
    if (ed::ShowPinContextMenu(&clickedPinId)) {
        commitActivePinConstraintEdit();
        m_contextPinId = clickedPinId;
        ImGui::OpenPopup("Pin Context Menu");
        m_isContextMenuInitialized = false;
    } else if (!ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId)) {
        if (ed::PinId dblPin = ed::GetDoubleClickedPin(); dblPin != ed::PinId::Invalid) {
            commitActivePinConstraintEdit();
            m_contextPinId = dblPin;
            ImGui::OpenPopup("Pin Context Menu");
            m_isContextMenuInitialized = false;
        }
    }
    if (ed::ShowWaypointContextMenu(&m_contextWaypointLinkId, &m_contextWaypointIndex)) {
        ImGui::OpenPopup("Waypoint Context Menu");
    }
    if (ed::ShowLinkContextMenu(&m_contextLinkId, &m_contextLinkCanvasPos, &m_contextLinkInsertIndex)) {
        ImGui::OpenPopup("Link Context Menu");
    }
    ed::Resume();

    if (ed::ShowBackgroundContextMenu()) {
        ed::Suspend();
        m_recipePicker.contextDismissed = false;
        ImGui::OpenPopup("Create new node");
        m_storedPopupPosition = ImGui::GetMousePos();
        m_selectedPortId = static_cast<uint64_t>(-1);
        ed::Resume();
    }
}

void FactoryNodeEditor::handlePopups() {
    ed::Suspend();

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
                        ScopedFont mathFontScope(FontRegistry::resolveMathFont());
                        if (m_solver->isNodeGoalBottlenecked(node->id)) {
                            ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.2f, 1.0f),
                                               "Goal Saturation: %.1f%% (Bottlenecked)", sat * 100.0);
                        } else {
                            ImGui::TextColored(ImVec4(0.35f, 0.85f, 0.35f, 1.0f),
                                               "Goal Saturation: %.1f%%", sat * 100.0);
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
                m_contextPinEdited = true;
                m_contextPinCurrentValid = mres.valid;
                if (mres.valid) {
                    m_contextPinCurrentExpr = mres.current_text;
                    // Only solve LIVE if graph is small
                    if (!hugeGraph) {
                        m_graph->setPortConstraintExpr(port->id, m_contextPinCurrentExpr, m_graph->getRateUnit());
                        runSolve(/*updateDebugTiming=*/false);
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
                    m_contextPinEdited = true;
                    m_contextPinCurrentExpr = mres.current_text;
                    m_contextPinCurrentValid = true;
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
                ScopedFont mathFontScope(FontRegistry::resolveMathFont());
                if (m_solver->isGoalBottlenecked(port->id)) {
                    ImGui::TextColored(ImVec4(0.95f, 0.45f, 0.2f, 1.0f),
                                       "Goal Saturation: %.1f%% (Bottlenecked)", saturation * 100.0);
                } else {
                    ImGui::TextColored(ImVec4(0.35f, 0.85f, 0.35f, 1.0f),
                                       "Goal Saturation: %.1f%%", saturation * 100.0);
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
    }

    if (ImGui::BeginPopup("Waypoint Context Menu")) {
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
        ImGui::EndPopup();
    }

    if (ImGui::BeginPopup("Link Context Menu")) {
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
                    m_pendingSelectWaypoint = std::make_pair(connection->id, static_cast<int>(insertIdx));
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
        ImGui::EndPopup();
    }

    drawRecipePickerPopup();
    ed::Resume();
}

std::string FactoryNodeEditor::resolveSelectedPickerMachineId(const Recipe& recipe) const {
    const auto& gameData = m_graph->getGameData();
    const auto& visibility = m_graph->getEntityVisibility();

    if (m_recipeSearchState.hasTabs() && m_recipePicker.activeTabIndex >= 0) {
        const auto tabMode = m_recipeSearchState.effectiveTabMode();
        const size_t tabIdx = static_cast<size_t>(m_recipePicker.activeTabIndex);
        if (tabMode == gamedata::RecipePickerTabMode::ByMachine &&
            tabIdx < gameData.machines.size() &&
            visibility.isMachineVisible(tabIdx)) {
            const std::string& machId = gameData.machines[tabIdx].id;
            if (gameData.canMachineRunRecipe(machId, recipe.id)) {
                return machId;
            }
        } else if (tabMode == gamedata::RecipePickerTabMode::Custom &&
                   tabIdx < gameData.recipe_picker.tabs.custom_tabs.size()) {
            const auto& ctab = gameData.recipe_picker.tabs.custom_tabs[tabIdx];
            if (ctab.icon_machine.has_value()) {
                auto mit = gameData.machine_index.find(*ctab.icon_machine);
                if (mit != gameData.machine_index.end() &&
                    visibility.isMachineVisible(mit->second) &&
                    gameData.canMachineRunRecipe(*ctab.icon_machine, recipe.id)) {
                    return *ctab.icon_machine;
                }
            }
        }
    }

    // If user filtered explicitly by machine token(s) (e.g. `m:mega` or Machine quick scope)
    // and exactly one visible compatible machine matches, place with that machine.
    const auto& parsed = m_recipeSearchState.lastParsedQuery();
    std::vector<std::string_view> machineTokens;
    for (const auto& tok : parsed.tokens) {
        if (tok.field == gamedata::RecipeSearchField::Machine && !tok.text.empty()) {
            machineTokens.push_back(tok.text);
        }
    }
    if (!machineTokens.empty()) {
        std::string uniqueMatch;
        size_t matchCount = 0;
        for (const std::string& mId : recipe.compatible_machine_ids) {
            auto mit = gameData.machine_index.find(mId);
            if (mit == gameData.machine_index.end() || !visibility.isMachineVisible(mit->second)) {
                continue;
            }
            const Machine& m = gameData.machines[mit->second];
            const std::string nameLower = gamedata::RecipeSearchIndex::toAsciiLower(m.name);
            const std::string idLower = gamedata::RecipeSearchIndex::toAsciiLower(m.id);
            bool allMatch = true;
            for (std::string_view tok : machineTokens) {
                if (nameLower.find(tok) == std::string::npos && idLower.find(tok) == std::string::npos) {
                    allMatch = false;
                    break;
                }
            }
            if (allMatch) {
                uniqueMatch = mId;
                if (++matchCount > 1) {
                    break;
                }
            }
        }
        if (matchCount == 1) {
            return uniqueMatch;
        }
    }

    return {};
}

void FactoryNodeEditor::confirmRecipeSelection(
    const Recipe& recipe,
    bool hasActiveContext,
    const std::string& portResourceKey,
    bool portIsInput) {
    const auto& gameData = m_graph->getGameData();

    const uint64_t fromPort = hasActiveContext ? m_selectedPortId : static_cast<uint64_t>(-1);
    ImVec2 nodePos = ed::ScreenToCanvas(m_storedPopupPosition);

    if (hasActiveContext) {
        auto& style = ImGui::GetStyle();
        const float port_h = std::max(24.0f, ImGui::GetFontSize());
        const float space_y = style.ItemSpacing.y;
        const float space_x = style.ItemSpacing.x;
        const float pad_y = ed::GetStyle().NodePadding.y;
        const float pad_x = ed::GetStyle().NodePadding.x;

        auto getColMetrics = [&](const std::vector<RecipePort>& ports, const std::string& targetKey) {
            float max_w = 0.0f;
            int count = 0;
            int target_idx = -1;

            for (const auto& p : ports) {
                std::string rKey = p.res.value_or("");
                if (rKey.empty()) continue;

                if (rKey == targetKey) target_idx = count;

                float w = 24.0f + 30.0f + space_x;
                if (SettingsManager::instance().getSettings().showResourceNames) {
                    if (const Resource* res = gameData.findResource(rKey)) {
                        w += space_x + ImGui::CalcTextSize(res->name.c_str()).x;
                    }
                }
                max_w = std::max(max_w, w);
                count++;
            }

            float h = (count > 0) ? (count * port_h + (count - 1) * space_y) : 0.0f;
            return std::make_tuple(h, max_w, target_idx);
        };

        const bool is_target_input = !portIsInput;
        auto [in_h, in_w, in_idx] = getColMetrics(recipe.in, is_target_input ? portResourceKey : "");
        auto [out_h, out_w, out_idx] = getColMetrics(recipe.out, !is_target_input ? portResourceKey : "");
        const int target_idx = is_target_input ? in_idx : out_idx;

        if (target_idx != -1) {
            const float node_h = std::max(48.0f, std::max(in_h, out_h));
            const float col_h = is_target_input ? in_h : out_h;
            const float col_offset_y = (node_h - col_h) * 0.5f;
            const float port_y_rel = pad_y + col_offset_y + target_idx * (port_h + space_y) + (port_h * 0.5f);
            nodePos.y -= port_y_rel;
            if (!is_target_input) {
                const float node_w = pad_x + in_w + space_x + 48.0f + space_x + out_w + pad_x;
                nodePos.x -= node_w;
            }
        }
    }

    const std::string selectedMachineId = resolveSelectedPickerMachineId(recipe);
    executeCommand(std::make_unique<AddNodeCommand>(
        recipe.name, recipe.id, fromPort, Vec2{nodePos.x, nodePos.y}, selectedMachineId));
    m_selectedPortId = static_cast<uint64_t>(-1);
    ImGui::CloseCurrentPopup();
}

void FactoryNodeEditor::drawRecipePickerPopup() {
    ImGuiViewport* vp = ImGui::GetMainViewport();
    const ImVec2 workPos = vp ? vp->WorkPos : ImVec2(0.0f, 0.0f);
    const ImVec2 workSize = vp ? vp->WorkSize : ImVec2(1280.0f, 720.0f);
    const float maxW = std::max(320.0f, workSize.x - 24.0f);
    const float maxH = std::max(260.0f, workSize.y - 24.0f);
    const float minW = std::min(640.0f, maxW);
    const float minH = std::min(380.0f, maxH);
    const ImVec2 targetSize(
        std::clamp(m_recipePicker.popupSize.x, minW, maxW),
        std::clamp(m_recipePicker.popupSize.y, minH, maxH));

    ImVec2 targetPos = m_storedPopupPosition;
    if (targetPos.x <= workPos.x && targetPos.y <= workPos.y) {
        targetPos = ImVec2(workPos.x + (workSize.x - targetSize.x) * 0.5f,
                           workPos.y + (workSize.y - targetSize.y) * 0.5f);
    }
    targetPos.x = std::clamp(targetPos.x, workPos.x + 12.0f,
                             std::max(workPos.x + 12.0f, workPos.x + workSize.x - targetSize.x - 12.0f));
    targetPos.y = std::clamp(targetPos.y, workPos.y + 12.0f,
                             std::max(workPos.y + 12.0f, workPos.y + workSize.y - targetSize.y - 12.0f));

    ImGui::SetNextWindowPos(targetPos, ImGuiCond_Appearing);
    ImGui::SetNextWindowSize(targetSize, ImGuiCond_Appearing);
    ImGui::SetNextWindowSizeConstraints(ImVec2(minW, minH), ImVec2(maxW, maxH));

    const ImGuiID popupId = ImGui::GetID("Create new node");
    const ImGuiWindowFlags popupFlags =
        ImGuiWindowFlags_NoTitleBar |
        ImGuiWindowFlags_NoSavedSettings |
        ImGuiWindowFlags_NoScrollbar |
        ImGuiWindowFlags_NoScrollWithMouse |
        ImGuiWindowFlags_NoNavInputs;

    if (!ImGui::BeginPopupEx(popupId, popupFlags)) {
        m_recipePickerOpen = false;
        m_recipePicker.contextDismissed = false;

        auto* detailContext = reinterpret_cast<ax::NodeEditor::Detail::EditorContext*>(m_context);
        bool isCreatingItem = false;
        if (detailContext && detailContext->GetItemCreator().m_IsActive) {
            isCreatingItem = true;
        }
        if (!isCreatingItem) {
            m_selectedPortId = static_cast<uint64_t>(-1);
        }
        return;
    }

    m_recipePickerOpen = true;
    m_recipePicker.popupSize = ImGui::GetWindowSize();

    if (ImGui::IsWindowAppearing()) {
        m_recipePicker.searchBuffer[0] = '\0';
        m_recipePicker.quickScope = gamedata::RecipeSearchScope::Any;
        m_recipePicker.activeTabIndex = -1;
        m_recipePicker.enumFilters.clear();
        m_recipePicker.tristateFilters.clear();
        m_recipePicker.rangeFilters.clear();
        m_recipePicker.rangeTextBufs.clear();
        m_recipePicker.highlightRow = 0;
        m_recipePicker.scrollToHighlight = false;
        m_recipePicker.scrollToActiveTab = false;
        m_recipePicker.focusSearchNextFrame = true;
        m_recipeSearchState.reset();
    }

    const auto& gameData = m_graph->getGameData();
    const auto& visibility = m_graph->getEntityVisibility();
    const auto& resolvedGlobals = m_graph->getResolvedGlobals();
    const uint64_t globalsRevision = m_graph->getGlobalsRevision();
    const bool isDark = SettingsManager::instance().getSettings().themeName == "Dark";

    // Theme-aware chip/badge colors
    const ImU32 colTextPrimary  = ImGui::GetColorU32(ImGuiCol_Text);
    const ImU32 colTextMuted    = ImGui::GetColorU32(ImGuiCol_TextDisabled);
    const ImU32 colChipBg       = isDark ? IM_COL32(46, 50, 58, 220) : IM_COL32(232, 236, 242, 240);
    const ImU32 colChipBorder   = isDark ? IM_COL32(72, 78, 90, 200) : IM_COL32(190, 198, 210, 220);
    const ImU32 colSetupBg      = isDark ? IM_COL32(48, 44, 62, 210) : IM_COL32(236, 232, 248, 230);
    const ImU32 colSetupBorder  = isDark ? IM_COL32(130, 110, 190, 210) : IM_COL32(138, 114, 196, 210);
    const ImU32 colMetaBg       = isDark ? IM_COL32(36, 62, 92, 220) : IM_COL32(216, 234, 252, 240);
    const ImU32 colMetaBorder   = isDark ? IM_COL32(70, 128, 192, 200) : IM_COL32(120, 170, 224, 220);
    const ImU32 colMetaText     = isDark ? IM_COL32(172, 214, 255, 255) : IM_COL32(20, 72, 130, 255);
    const ImU32 colChanceText   = isDark ? IM_COL32(230, 182, 96, 255) : IM_COL32(158, 96, 0, 255);
    const ImU32 colDivider      = isDark ? IM_COL32(84, 88, 98, 180) : IM_COL32(180, 186, 196, 200);
    const ImU32 colRowAccent    = isDark ? IM_COL32(55, 148, 255, 255) : IM_COL32(0, 102, 184, 255);
    const ImVec4 colActivePill  = isDark ? ImVec4(0.18f, 0.44f, 0.72f, 0.90f) : ImVec4(0.14f, 0.48f, 0.82f, 0.90f);
    const ImVec4 colActiveText  = ImVec4(1.0f, 1.0f, 1.0f, 1.0f);
    const ImVec4 colWarnPill    = isDark ? ImVec4(0.62f, 0.34f, 0.14f, 0.90f) : ImVec4(0.84f, 0.46f, 0.12f, 0.90f);

    const float fontSize = ImGui::GetFontSize();
    const float lineH = ImGui::GetTextLineHeight();
    const float frameH = ImGui::GetFrameHeight();

    // Resolve optional pin-drag context
    std::string portResourceKey;
    bool portIsInput = false;
    bool hasActiveContext =
        !m_recipePicker.contextDismissed &&
        (m_selectedPortId != static_cast<uint64_t>(-1));
    if (hasActiveContext) {
        if (const Port* p = m_graph->getPort(m_selectedPortId)) {
            portResourceKey = p->resource_key;
            portIsInput = m_graph->isInputPort(m_selectedPortId);
        } else {
            hasActiveContext = false;
        }
    }

    auto syncSearchState = [&]() -> bool {
        const gamedata::RecipeSearchContextKind kind = (!hasActiveContext || m_recipePicker.contextDismissed)
            ? gamedata::RecipeSearchContextKind::All
            : (portIsInput ? gamedata::RecipeSearchContextKind::ProducingResource
                           : gamedata::RecipeSearchContextKind::ConsumingResource);
        gamedata::RecipePickerRequest req;
        req.raw_query = m_recipePicker.searchBuffer;
        req.quick_scope = m_recipePicker.quickScope;
        req.context_kind = kind;
        req.context_resource_id = portResourceKey;
        req.visibility = &visibility;
        req.globals = &resolvedGlobals;
        req.globals_revision = globalsRevision;
        req.active_tab_index = m_recipePicker.activeTabIndex;
        req.enum_filters = m_recipePicker.enumFilters;
        req.tristate_filters = m_recipePicker.tristateFilters;
        req.range_filters = m_recipePicker.rangeFilters;
        req.sort_kind = m_recipePicker.sortKind;
        req.custom_sort_index = m_recipePicker.customSortIndex;
        req.sort_descending = m_recipePicker.sortDescending;
        return m_recipeSearchState.update(gameData, m_recipeSearchIndex, req);
    };

    // Keep match count accurate on frame 1 (no 1-frame 0/N flash).
    bool filterChanged = syncSearchState();

    const bool hasPackTabs = gameData.hasRecipePickerTabs();
    const bool showRail = hasPackTabs && !m_recipePicker.railCollapsed;

    bool anyInnerPopupOpen = false;
    bool rangeInputActive = false;
    bool searchInputActive = false;
    bool searchEnterPressed = false;
    std::string hoveredTooltip;

    // ------------------------------------------------------------------------
    // Zone 1A: Top Search Row
    // ------------------------------------------------------------------------
    {
        if (hasPackTabs) {
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            const ImVec2 btnSize(frameH, frameH);
            if (ImGui::Button("##toggle_rail", btnSize)) {
                m_recipePicker.railCollapsed = !m_recipePicker.railCollapsed;
                m_recipePicker.focusSearchNextFrame = true;
            }
            ImGui::PopItemFlag();
            const ImVec2 rMin = ImGui::GetItemRectMin();
            const ImVec2 rMax = ImGui::GetItemRectMax();
            drawVectorChevron(
                ImGui::GetWindowDrawList(),
                ImVec2((rMin.x + rMax.x) * 0.5f, (rMin.y + rMax.y) * 0.5f),
                4.5f, m_recipePicker.railCollapsed, colTextPrimary);
            if (ImGui::IsItemHovered()) {
                hoveredTooltip = m_recipePicker.railCollapsed
                    ? "Show Machine / Category Rail"
                    : "Collapse Machine / Category Rail";
            }
            ImGui::SameLine();
        }

        // Precompute right-side badge width so search box stretches cleanly
        const size_t totalVisibleRecipes = m_recipeSearchIndex.recipeCount();
        const size_t curMatchCount = m_recipeSearchState.results().size();
        const std::string countText =
            gamedata::formatWaivedCountWithCommas(curMatchCount) + " / " +
            gamedata::formatWaivedCountWithCommas(totalVisibleRecipes);
        const float countW = ImGui::CalcTextSize(countText.c_str()).x + 12.0f;
        const bool hasSearchText = (m_recipePicker.searchBuffer[0] != '\0');
        const float clearBtnW = hasSearchText ? (frameH + ImGui::GetStyle().ItemSpacing.x) : 0.0f;

        float contextChipW = 0.0f;
        std::string contextChipLabel;
        const Resource* contextRes = nullptr;
        if (hasActiveContext) {
            contextRes = gameData.findResource(portResourceKey);
            const std::string resName = contextRes ? contextRes->name : portResourceKey;
            contextChipLabel = (portIsInput ? "Output: " : "Input: ") + resName;
            contextChipW = ImGui::CalcTextSize(contextChipLabel.c_str()).x + fontSize + 32.0f + ImGui::GetStyle().ItemSpacing.x;
        }

        const float searchW = std::max(
            140.0f,
            ImGui::GetContentRegionAvail().x - clearBtnW - contextChipW - countW - ImGui::GetStyle().ItemSpacing.x);

        if (m_recipePicker.focusSearchNextFrame) {
            ImGui::SetKeyboardFocusHere();
            m_recipePicker.focusSearchNextFrame = false;
        }
        ImGui::SetNextItemWidth(searchW);
        // CallbackHistory + CallbackCompletion prevent InputText from yielding focus on Up/Down/Tab.
        const ImGuiInputTextFlags searchFlags =
            ImGuiInputTextFlags_EnterReturnsTrue |
            ImGuiInputTextFlags_CallbackHistory |
            ImGuiInputTextFlags_CallbackCompletion;
        auto noopSearchCallback = +[](ImGuiInputTextCallbackData*) -> int { return 0; };
        searchEnterPressed = ImGui::InputTextWithHint(
            "##recipe_search",
            "Search recipes... (in: out: m: cat: setup:)",
            m_recipePicker.searchBuffer,
            sizeof(m_recipePicker.searchBuffer),
            searchFlags,
            noopSearchCallback);
        searchInputActive = ImGui::IsItemActive();

        if (hasSearchText) {
            ImGui::SameLine();
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            if (ImGui::Button("##clear_recipe_search", ImVec2(frameH, frameH))) {
                m_recipePicker.searchBuffer[0] = '\0';
                m_recipePicker.focusSearchNextFrame = true;
            }
            ImGui::PopItemFlag();
            const ImVec2 cMin = ImGui::GetItemRectMin();
            const ImVec2 cMax = ImGui::GetItemRectMax();
            drawVectorCloseCross(
                ImGui::GetWindowDrawList(),
                ImVec2((cMin.x + cMax.x) * 0.5f, (cMin.y + cMax.y) * 0.5f),
                4.0f, colTextPrimary);
            if (ImGui::IsItemHovered()) {
                hoveredTooltip = "Clear search query";
            }
        }

        if (hasActiveContext) {
            ImGui::SameLine();
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            ImGui::PushStyleColor(ImGuiCol_Button, colActivePill);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(colActivePill.x * 1.12f, colActivePill.y * 1.12f, colActivePill.z * 1.12f, 1.0f));
            ImGui::PushStyleColor(ImGuiCol_Text, colActiveText);
            const float chipTotalW = contextChipW - ImGui::GetStyle().ItemSpacing.x;
            if (ImGui::Button("##context_chip", ImVec2(chipTotalW, frameH))) {
                m_recipePicker.contextDismissed = true;
                m_recipePicker.focusSearchNextFrame = true;
            }
            const ImVec2 rMin = ImGui::GetItemRectMin();
            const ImVec2 rMax = ImGui::GetItemRectMax();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            float cx = rMin.x + 6.0f;
            const float cy = (rMin.y + rMax.y) * 0.5f;
            if (contextRes) {
                ImTextureID resTex = IconCache::instance().getResourceIcon(m_iconPackageId, *contextRes);
                dl->AddImage(resTex, ImVec2(cx, cy - fontSize * 0.5f), ImVec2(cx + fontSize, cy + fontSize * 0.5f));
                cx += fontSize + 4.0f;
            }
            dl->AddText(ImVec2(cx, cy - lineH * 0.5f), IM_COL32(255, 255, 255, 255), contextChipLabel.c_str());
            drawVectorCloseCross(dl, ImVec2(rMax.x - 10.0f, cy), 3.6f, IM_COL32(255, 255, 255, 235));
            ImGui::PopStyleColor(3);
            ImGui::PopItemFlag();
            if (ImGui::IsItemHovered()) {
                hoveredTooltip = "Filtering by dragged pin resource. Click to clear and browse all recipes.";
            }
        }

        ImGui::SameLine();
        const float remX = ImGui::GetContentRegionAvail().x;
        const float txtW = ImGui::CalcTextSize(countText.c_str()).x;
        if (remX > txtW) {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + remX - txtW);
        }
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%s", countText.c_str());
    }

    // ------------------------------------------------------------------------
    // Zone 1B: Quick Scope Chips + Pack Filters + Sort Bar
    // ------------------------------------------------------------------------
    {
        auto drawScopeChip = [&](const char* label, gamedata::RecipeSearchScope scope, bool isFirst) {
            const bool active = (m_recipePicker.quickScope == scope);
            if (!isFirst) ImGui::SameLine(0.0f, 4.0f);
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            if (active) {
                ImGui::PushStyleColor(ImGuiCol_Button, colActivePill);
                ImGui::PushStyleColor(ImGuiCol_Text, colActiveText);
            }
            if (ImGui::SmallButton(label)) {
                m_recipePicker.quickScope = scope;
                m_recipePicker.focusSearchNextFrame = true;
            }
            if (active) {
                ImGui::PopStyleColor(2);
            }
            ImGui::PopItemFlag();
        };
        drawScopeChip("Any##scope_any", gamedata::RecipeSearchScope::Any, true);
        drawScopeChip("Input##scope_in", gamedata::RecipeSearchScope::Input, false);
        drawScopeChip("Output##scope_out", gamedata::RecipeSearchScope::Output, false);
        drawScopeChip("Machine##scope_mach", gamedata::RecipeSearchScope::Machine, false);

        // Pack-defined filters
        for (size_t fi = 0; fi < gameData.recipe_picker.filters.size(); ++fi) {
            const auto& fdef = gameData.recipe_picker.filters[fi];
            ImGui::PushID(static_cast<int>(fi));
            ImGui::SameLine(0.0f, 8.0f);

            if (fdef.type == gamedata::RecipePickerFilterType::Enum) {
                const gamedata::OptionSet* oset = gameData.findOptionSet(fdef.option_set);
                std::string& selectedKey = m_recipePicker.enumFilters[fdef.id];
                std::string preview = fdef.label + ": ";
                if (selectedKey.empty()) {
                    preview += "Any";
                } else if (oset) {
                    if (const auto* opt = oset->findOption(selectedKey)) {
                        preview += opt->label.empty() ? opt->key : opt->label;
                    } else {
                        preview += selectedKey;
                    }
                } else {
                    preview += selectedKey;
                }
                const float comboW = std::clamp(ImGui::CalcTextSize(preview.c_str()).x + 34.0f, 96.0f, 170.0f);
                ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
                ImGui::SetNextItemWidth(comboW);
                if (ImGui::BeginCombo("##enum_filter", preview.c_str())) {
                    anyInnerPopupOpen = true;
                    if (fdef.allow_none) {
                        const bool isSel = selectedKey.empty();
                        if (ImGui::Selectable("Any", isSel)) {
                            selectedKey.clear();
                            m_recipePicker.focusSearchNextFrame = true;
                        }
                        if (isSel) ImGui::SetItemDefaultFocus();
                    }
                    if (oset) {
                        for (const auto& opt : oset->options) {
                            const bool isSel = (selectedKey == opt.key);
                            ImGui::PushID(opt.key.c_str());
                            if (!opt.badge_color.empty()) {
                                const ImU32 dotCol = parseHexColorU32(opt.badge_color, colTextPrimary);
                                const ImVec2 p = ImGui::GetCursorScreenPos();
                                ImGui::GetWindowDrawList()->AddCircleFilled(
                                    ImVec2(p.x + 5.0f, p.y + lineH * 0.5f), 4.0f, dotCol);
                                ImGui::Dummy(ImVec2(12.0f, lineH));
                                ImGui::SameLine(0.0f, 4.0f);
                            }
                            const std::string& optLabel = opt.label.empty() ? opt.key : opt.label;
                            if (ImGui::Selectable(optLabel.c_str(), isSel)) {
                                selectedKey = opt.key;
                                m_recipePicker.focusSearchNextFrame = true;
                            }
                            if (isSel) ImGui::SetItemDefaultFocus();
                            ImGui::PopID();
                        }
                    }
                    ImGui::EndCombo();
                }
                ImGui::PopItemFlag();
            } else if (fdef.type == gamedata::RecipePickerFilterType::Tristate) {
                auto& state = m_recipePicker.tristateFilters[fdef.id];
                std::string btnLabel = fdef.label;
                int pushedColors = 0;
                ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
                if (state == gamedata::RecipePickerTristate::Yes) {
                    btnLabel += ": Yes";
                    ImGui::PushStyleColor(ImGuiCol_Button, colActivePill);
                    ImGui::PushStyleColor(ImGuiCol_Text, colActiveText);
                    pushedColors = 2;
                } else if (state == gamedata::RecipePickerTristate::No) {
                    btnLabel += ": No";
                    ImGui::PushStyleColor(ImGuiCol_Button, colWarnPill);
                    ImGui::PushStyleColor(ImGuiCol_Text, colActiveText);
                    pushedColors = 2;
                } else {
                    btnLabel += ": Any";
                }
                if (ImGui::SmallButton(btnLabel.c_str())) {
                    if (state == gamedata::RecipePickerTristate::Any) state = gamedata::RecipePickerTristate::Yes;
                    else if (state == gamedata::RecipePickerTristate::Yes) state = gamedata::RecipePickerTristate::No;
                    else state = gamedata::RecipePickerTristate::Any;
                    m_recipePicker.focusSearchNextFrame = true;
                }
                if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) {
                    state = gamedata::RecipePickerTristate::Any;
                    m_recipePicker.focusSearchNextFrame = true;
                }
                if (pushedColors > 0) {
                    ImGui::PopStyleColor(pushedColors);
                }
                ImGui::PopItemFlag();
                if (ImGui::IsItemHovered()) {
                    hoveredTooltip = fdef.label + " filter (click to cycle Any / Yes / No, right-click to reset)";
                }
            } else if (fdef.type == gamedata::RecipePickerFilterType::Range) {
                auto& bufs = m_recipePicker.rangeTextBufs[fdef.id];
                auto& rng = m_recipePicker.rangeFilters[fdef.id];
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("%s:", fdef.label.c_str());
                ImGui::SameLine(0.0f, 3.0f);

                char minBuf[32] = {};
                std::snprintf(minBuf, sizeof(minBuf), "%s", bufs.first.c_str());
                ImGui::SetNextItemWidth(52.0f);
                if (ImGui::InputTextWithHint("##rmin", "Min", minBuf, sizeof(minBuf))) {
                    bufs.first = minBuf;
                    rng.min_val = parseOptionalFiniteDouble(bufs.first);
                }
                if (ImGui::IsItemActive()) {
                    rangeInputActive = true;
                }

                ImGui::SameLine(0.0f, 2.0f);
                ImGui::TextDisabled("-");
                ImGui::SameLine(0.0f, 2.0f);

                char maxBuf[32] = {};
                std::snprintf(maxBuf, sizeof(maxBuf), "%s", bufs.second.c_str());
                ImGui::SetNextItemWidth(52.0f);
                if (ImGui::InputTextWithHint("##rmax", "Max", maxBuf, sizeof(maxBuf))) {
                    bufs.second = maxBuf;
                    rng.max_val = parseOptionalFiniteDouble(bufs.second);
                }
                if (ImGui::IsItemActive()) {
                    rangeInputActive = true;
                }

                if (!fdef.unit.empty()) {
                    ImGui::SameLine(0.0f, 3.0f);
                    ImGui::TextDisabled("%s", fdef.unit.c_str());
                }
            }
            ImGui::PopID();
        }

        // Determine if any non-default filter/scope/tab is active
        bool anyFilterActive = (m_recipePicker.quickScope != gamedata::RecipeSearchScope::Any) ||
                               (m_recipePicker.activeTabIndex >= 0);
        if (!anyFilterActive) {
            for (const auto& [_, v] : m_recipePicker.enumFilters) {
                if (!v.empty()) { anyFilterActive = true; break; }
            }
        }
        if (!anyFilterActive) {
            for (const auto& [_, v] : m_recipePicker.tristateFilters) {
                if (v != gamedata::RecipePickerTristate::Any) { anyFilterActive = true; break; }
            }
        }
        if (!anyFilterActive) {
            for (const auto& [_, v] : m_recipePicker.rangeFilters) {
                if (v.active()) { anyFilterActive = true; break; }
            }
        }

        if (anyFilterActive) {
            ImGui::SameLine(0.0f, 8.0f);
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            if (ImGui::SmallButton("Reset##reset_picker_filters")) {
                m_recipePicker.quickScope = gamedata::RecipeSearchScope::Any;
                m_recipePicker.activeTabIndex = -1;
                m_recipePicker.enumFilters.clear();
                m_recipePicker.tristateFilters.clear();
                m_recipePicker.rangeFilters.clear();
                m_recipePicker.rangeTextBufs.clear();
                m_recipePicker.focusSearchNextFrame = true;
            }
            ImGui::PopItemFlag();
        }

        // Right-aligned Sort selector + Asc/Desc button
        std::string sortLabel = "Relevance";
        switch (m_recipePicker.sortKind) {
            case gamedata::RecipePickerSortKind::Relevance: sortLabel = "Relevance"; break;
            case gamedata::RecipePickerSortKind::Name:      sortLabel = "Name"; break;
            case gamedata::RecipePickerSortKind::CraftTime: sortLabel = "Craft Time"; break;
            case gamedata::RecipePickerSortKind::Inputs:    sortLabel = "Inputs"; break;
            case gamedata::RecipePickerSortKind::Custom:
                if (m_recipePicker.customSortIndex >= 0 &&
                    static_cast<size_t>(m_recipePicker.customSortIndex) < gameData.recipe_picker.sorts.size()) {
                    sortLabel = gameData.recipe_picker.sorts[static_cast<size_t>(m_recipePicker.customSortIndex)].label;
                }
                break;
        }

        const bool showDirToggle = (m_recipePicker.sortKind != gamedata::RecipePickerSortKind::Relevance);
        const float sortComboW = 112.0f;
        const float sortBlockW = ImGui::CalcTextSize("Sort:").x + 6.0f + sortComboW +
                                 (showDirToggle ? (frameH + 4.0f) : 0.0f);
        const float availForSort = ImGui::GetContentRegionAvail().x;
        if (availForSort > sortBlockW + 10.0f) {
            ImGui::SameLine(ImGui::GetCursorPosX() + availForSort - sortBlockW);
        } else {
            ImGui::SameLine(0.0f, 8.0f);
        }
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Sort:");
        ImGui::SameLine(0.0f, 4.0f);
        ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
        ImGui::SetNextItemWidth(sortComboW);
        if (ImGui::BeginCombo("##recipe_sort", sortLabel.c_str())) {
            anyInnerPopupOpen = true;
            auto sortItem = [&](const char* lbl, gamedata::RecipePickerSortKind kind, int customIdx) {
                const bool sel = (m_recipePicker.sortKind == kind) &&
                                 (kind != gamedata::RecipePickerSortKind::Custom || m_recipePicker.customSortIndex == customIdx);
                if (ImGui::Selectable(lbl, sel)) {
                    m_recipePicker.sortKind = kind;
                    m_recipePicker.customSortIndex = customIdx;
                    m_recipePicker.focusSearchNextFrame = true;
                }
                if (sel) ImGui::SetItemDefaultFocus();
            };
            sortItem("Relevance", gamedata::RecipePickerSortKind::Relevance, -1);
            sortItem("Name", gamedata::RecipePickerSortKind::Name, -1);
            sortItem("Craft Time", gamedata::RecipePickerSortKind::CraftTime, -1);
            sortItem("Inputs", gamedata::RecipePickerSortKind::Inputs, -1);
            if (!gameData.recipe_picker.sorts.empty()) {
                ImGui::Separator();
                for (size_t si = 0; si < gameData.recipe_picker.sorts.size(); ++si) {
                    const auto& sdef = gameData.recipe_picker.sorts[si];
                    ImGui::PushID(static_cast<int>(si));
                    sortItem(sdef.label.c_str(), gamedata::RecipePickerSortKind::Custom, static_cast<int>(si));
                    ImGui::PopID();
                }
            }
            ImGui::EndCombo();
        }
        if (showDirToggle) {
            ImGui::SameLine(0.0f, 4.0f);
            if (ImGui::Button("##sort_dir", ImVec2(frameH, frameH))) {
                m_recipePicker.sortDescending = !m_recipePicker.sortDescending;
                m_recipePicker.focusSearchNextFrame = true;
            }
            const ImVec2 dMin = ImGui::GetItemRectMin();
            const ImVec2 dMax = ImGui::GetItemRectMax();
            drawVectorSortArrow(
                ImGui::GetWindowDrawList(),
                ImVec2((dMin.x + dMax.x) * 0.5f, (dMin.y + dMax.y) * 0.5f),
                4.5f, m_recipePicker.sortDescending, colTextPrimary);
            if (ImGui::IsItemHovered()) {
                hoveredTooltip = m_recipePicker.sortDescending
                    ? "Sort order: Descending (click for Ascending)"
                    : "Sort order: Ascending (click for Descending)";
            }
        }
        ImGui::PopItemFlag();
    }

    ImGui::Separator();

    // ------------------------------------------------------------------------
    // Update Headless Search State after any query/filter/sort edits this frame
    // ------------------------------------------------------------------------
    if (m_recipePicker.contextDismissed) {
        hasActiveContext = false;
    }
    filterChanged = syncSearchState() || filterChanged;

    // Build visible rail entries (auto-hides 0-match tabs whenever filtering is active)
    struct RailEntry {
        int tabIndex = -1; // -1 = All
        std::string label;
        std::string iconMachineId;
        size_t count = 0;
    };
    std::vector<RailEntry> railEntries;
    bool hasAnyPackFilterActive = false;
    for (const auto& [_, v] : m_recipePicker.enumFilters) {
        if (!v.empty()) { hasAnyPackFilterActive = true; break; }
    }
    if (!hasAnyPackFilterActive) {
        for (const auto& [_, v] : m_recipePicker.tristateFilters) {
            if (v != gamedata::RecipePickerTristate::Any) { hasAnyPackFilterActive = true; break; }
        }
    }
    if (!hasAnyPackFilterActive) {
        for (const auto& [_, v] : m_recipePicker.rangeFilters) {
            if (v.active()) { hasAnyPackFilterActive = true; break; }
        }
    }
    const bool isFilteringForTabs =
        !m_recipeSearchState.lastParsedQuery().empty() || hasActiveContext || hasAnyPackFilterActive;

    if (showRail) {
        const auto& tabCounts = m_recipeSearchState.tabCounts();
        const auto tabMode = m_recipeSearchState.effectiveTabMode();
        railEntries.reserve(tabCounts.size() + 1);
        railEntries.push_back(RailEntry{-1, "All", {}, m_recipeSearchState.preTabMatchCount()});

        for (size_t ti = 0; ti < tabCounts.size(); ++ti) {
            if (tabMode == gamedata::RecipePickerTabMode::ByMachine &&
                !visibility.isMachineVisible(ti)) {
                continue;
            }
            const size_t cnt = tabCounts[ti];
            const int tabIdxInt = static_cast<int>(ti);
            if (isFilteringForTabs && cnt == 0 && tabIdxInt != m_recipePicker.activeTabIndex) {
                continue;
            }
            RailEntry entry;
            entry.tabIndex = tabIdxInt;
            entry.count = cnt;
            if (tabMode == gamedata::RecipePickerTabMode::ByMachine) {
                entry.label = gameData.machines[ti].name;
                entry.iconMachineId = gameData.machines[ti].id;
            } else if (tabMode == gamedata::RecipePickerTabMode::ByCategory) {
                entry.label = m_recipeSearchIndex.categories()[ti];
                entry.iconMachineId = m_recipeSearchIndex.categoryIconMachineId(ti);
            } else {
                const auto& ctab = gameData.recipe_picker.tabs.custom_tabs[ti];
                entry.label = ctab.label;
                if (ctab.icon_machine.has_value()) {
                    entry.iconMachineId = *ctab.icon_machine;
                }
            }
            railEntries.push_back(std::move(entry));
        }
    }

    // ------------------------------------------------------------------------
    // Unified Keyboard Navigation (NoNavInputs keeps ImGui Nav out of the way):
    //   Up/Down/PageUp/PageDown -> always move recipe highlight & scroll table
    //   Tab / Shift+Tab         -> cycle visible Machine/Category tab directly
    //   Enter                   -> confirm highlighted recipe (with selected machine)
    //   Esc                     -> close popup cleanly
    // ------------------------------------------------------------------------
    std::optional<uint32_t> confirmedRecipeIdx;
    if (!anyInnerPopupOpen) {
        const ImGuiIO& io = ImGui::GetIO();
        if (ImGui::IsKeyPressed(ImGuiKey_Escape)) {
            ImGui::CloseCurrentPopup();
        } else if (!rangeInputActive) {
            if (ImGui::IsKeyPressed(ImGuiKey_Tab, true) && !io.KeyCtrl && !io.KeyAlt &&
                showRail && railEntries.size() > 1) {
                size_t curRailPos = 0;
                for (size_t ri = 0; ri < railEntries.size(); ++ri) {
                    if (railEntries[ri].tabIndex == m_recipePicker.activeTabIndex) {
                        curRailPos = ri;
                        break;
                    }
                }
                const size_t nextRailPos = io.KeyShift
                    ? ((curRailPos + railEntries.size() - 1) % railEntries.size())
                    : ((curRailPos + 1) % railEntries.size());
                m_recipePicker.activeTabIndex = railEntries[nextRailPos].tabIndex;
                m_recipePicker.scrollToActiveTab = true;
                if (!searchInputActive) {
                    m_recipePicker.focusSearchNextFrame = true;
                }
                filterChanged = syncSearchState() || filterChanged;
            }

            const int curCountInt = static_cast<int>(m_recipeSearchState.results().size());
            if (filterChanged) {
                m_recipePicker.highlightRow = 0;
                m_recipePicker.scrollToHighlight = true;
            }
            if (curCountInt == 0) {
                m_recipePicker.highlightRow = 0;
            } else {
                m_recipePicker.highlightRow = std::clamp(m_recipePicker.highlightRow, 0, curCountInt - 1);
            }

            if (ImGui::IsKeyPressed(ImGuiKey_DownArrow, true)) {
                m_recipePicker.highlightRow = gamedata::stepRecipePickerHighlight(
                    m_recipePicker.highlightRow, curCountInt, +1);
                m_recipePicker.scrollToHighlight = true;
            } else if (ImGui::IsKeyPressed(ImGuiKey_UpArrow, true)) {
                m_recipePicker.highlightRow = gamedata::stepRecipePickerHighlight(
                    m_recipePicker.highlightRow, curCountInt, -1);
                m_recipePicker.scrollToHighlight = true;
            } else if (ImGui::IsKeyPressed(ImGuiKey_PageDown, true)) {
                m_recipePicker.highlightRow = gamedata::stepRecipePickerHighlight(
                    m_recipePicker.highlightRow, curCountInt, +std::max(1, m_recipePicker.lastVisibleRowCount));
                m_recipePicker.scrollToHighlight = true;
            } else if (ImGui::IsKeyPressed(ImGuiKey_PageUp, true)) {
                m_recipePicker.highlightRow = gamedata::stepRecipePickerHighlight(
                    m_recipePicker.highlightRow, curCountInt, -std::max(1, m_recipePicker.lastVisibleRowCount));
                m_recipePicker.scrollToHighlight = true;
            } else if (curCountInt > 0 &&
                       (searchEnterPressed ||
                        ImGui::IsKeyPressed(ImGuiKey_Enter) ||
                        ImGui::IsKeyPressed(ImGuiKey_KeypadEnter))) {
                confirmedRecipeIdx = m_recipeSearchState.results()[static_cast<size_t>(m_recipePicker.highlightRow)];
            }
        }
    }

    const auto& matchingIndices = m_recipeSearchState.results();
    int matchCountInt = static_cast<int>(matchingIndices.size());
    if (filterChanged && (anyInnerPopupOpen || rangeInputActive)) {
        m_recipePicker.highlightRow = 0;
        m_recipePicker.scrollToHighlight = true;
    }
    if (matchCountInt == 0) {
        m_recipePicker.highlightRow = 0;
    } else {
        m_recipePicker.highlightRow = std::clamp(m_recipePicker.highlightRow, 0, matchCountInt - 1);
    }

    // ------------------------------------------------------------------------
    // Zone 2: Left Vertical Scrollable Tab Rail (Clipped)
    // ------------------------------------------------------------------------
    if (showRail) {
        bool tabClicked = false;
        const float railWidth = std::clamp(ImGui::GetContentRegionAvail().x * 0.23f, 185.0f, 220.0f);
        if (ImGui::BeginChild("##RecipeTabRail", ImVec2(railWidth, 0.0f),
                              ImGuiChildFlags_Borders, ImGuiWindowFlags_NoNavInputs)) {
            const float tabRowH = std::max(24.0f, fontSize + 8.0f);
            const float tabIconSize = std::min(18.0f, fontSize + 2.0f);

            if (m_recipePicker.scrollToActiveTab) {
                for (size_t ri = 0; ri < railEntries.size(); ++ri) {
                    if (railEntries[ri].tabIndex == m_recipePicker.activeTabIndex) {
                        const float scrollY = ImGui::GetScrollY();
                        const float viewH = std::max(tabRowH, ImGui::GetWindowHeight());
                        const float targetTop = static_cast<float>(ri) * tabRowH;
                        const float targetBottom = targetTop + tabRowH;
                        if (targetTop < scrollY) {
                            ImGui::SetScrollY(targetTop);
                        } else if (targetBottom > scrollY + viewH) {
                            ImGui::SetScrollY(std::max(0.0f, targetBottom - viewH));
                        }
                        break;
                    }
                }
                m_recipePicker.scrollToActiveTab = false;
            }

            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            ImGuiListClipper railClipper;
            railClipper.Begin(static_cast<int>(railEntries.size()), tabRowH);
            while (railClipper.Step()) {
                for (int ri = railClipper.DisplayStart; ri < railClipper.DisplayEnd; ++ri) {
                    const RailEntry& entry = railEntries[static_cast<size_t>(ri)];
                    const bool isSelected = (entry.tabIndex == m_recipePicker.activeTabIndex);
                    ImGui::PushID(entry.tabIndex + 2);
                    const ImVec2 rowStart = ImGui::GetCursorScreenPos();
                    const float availW = ImGui::GetContentRegionAvail().x;
                    if (ImGui::Selectable("##tab_row", isSelected, ImGuiSelectableFlags_None, ImVec2(availW, tabRowH))) {
                        if (m_recipePicker.activeTabIndex != entry.tabIndex) {
                            m_recipePicker.activeTabIndex = entry.tabIndex;
                            tabClicked = true;
                        }
                        m_recipePicker.focusSearchNextFrame = true;
                    }
                    const bool hovered = ImGui::IsItemHovered();
                    ImDrawList* dl = ImGui::GetWindowDrawList();
                    const float midY = rowStart.y + tabRowH * 0.5f;
                    float x = rowStart.x + 5.0f;

                    if (!entry.iconMachineId.empty()) {
                        if (const Machine* mach = gameData.findMachine(entry.iconMachineId)) {
                            ImTextureID tex = IconCache::instance().getMachineIcon(m_iconPackageId, *mach);
                            dl->AddImage(tex, ImVec2(x, midY - tabIconSize * 0.5f),
                                         ImVec2(x + tabIconSize, midY + tabIconSize * 0.5f));
                            x += tabIconSize + 5.0f;
                        }
                    }

                    const std::string cntStr = gamedata::formatWaivedCountWithCommas(entry.count);
                    const float cntW = ImGui::CalcTextSize(cntStr.c_str()).x;
                    const float cntX = rowStart.x + availW - cntW - 6.0f;
                    const float labelBudget = std::max(16.0f, cntX - x - 6.0f);
                    const std::string dispLabel = truncateTextToWidth(entry.label, labelBudget);

                    const ImU32 lblCol = (entry.count == 0 && entry.tabIndex >= 0) ? colTextMuted : colTextPrimary;
                    dl->AddText(ImVec2(x, midY - lineH * 0.5f), lblCol, dispLabel.c_str());
                    dl->AddText(ImVec2(cntX, midY - lineH * 0.5f), colTextMuted, cntStr.c_str());

                    if (hovered && (dispLabel != entry.label)) {
                        hoveredTooltip = entry.label + " (" + cntStr + ")";
                    }
                    ImGui::PopID();
                }
            }
            ImGui::PopItemFlag();
        }
        ImGui::EndChild();
        if (tabClicked) {
            filterChanged = syncSearchState() || filterChanged;
            m_recipePicker.highlightRow = 0;
            m_recipePicker.scrollToHighlight = true;
            matchCountInt = static_cast<int>(matchingIndices.size());
        }
        ImGui::SameLine();
    }

    // ------------------------------------------------------------------------
    // Zone 3: Main Clipped Recipe Table (Strict Per-Craft, 2-line Fixed Height)
    // ------------------------------------------------------------------------
    m_lastRecipePickerDrawnRows = 0;
    const float rowHeight = std::max(48.0f, lineH * 2.0f + 14.0f);
    const float chipIconSize = std::min(18.0f, fontSize + 2.0f);
    const float chipH = std::max(chipIconSize + 4.0f, lineH + 4.0f);

    if (matchingIndices.empty()) {
        if (ImGui::BeginChild("##RecipeEmptyState", ImVec2(0.0f, 0.0f),
                              ImGuiChildFlags_Borders, ImGuiWindowFlags_NoNavInputs)) {
            const char* emptyMsg = "No recipes match the current search and filters.";
            const ImVec2 avail = ImGui::GetContentRegionAvail();
            const ImVec2 txtSize = ImGui::CalcTextSize(emptyMsg);
            ImGui::SetCursorPos(ImVec2(std::max(8.0f, (avail.x - txtSize.x) * 0.5f),
                                       std::max(16.0f, avail.y * 0.4f)));
            ImGui::TextDisabled("%s", emptyMsg);
        }
        ImGui::EndChild();
    } else {
        ImGui::PushStyleVar(ImGuiStyleVar_CellPadding, ImVec2(6.0f, 0.0f));
        const ImGuiTableFlags tableFlags =
            ImGuiTableFlags_SizingStretchProp |
            ImGuiTableFlags_ScrollY |
            ImGuiTableFlags_RowBg |
            ImGuiTableFlags_BordersInnerV |
            ImGuiTableFlags_BordersOuter;
        if (ImGui::BeginTable("RecipeList", 3, tableFlags, ImVec2(0.0f, 0.0f))) {
            ImGui::GetCurrentWindow()->Flags |= ImGuiWindowFlags_NoNavInputs;
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Inputs (Per Craft)", ImGuiTableColumnFlags_WidthStretch, 0.31f);
            ImGui::TableSetupColumn("Recipe & Machine", ImGuiTableColumnFlags_WidthStretch, 0.38f);
            ImGui::TableSetupColumn("Outputs (Per Craft)", ImGuiTableColumnFlags_WidthStretch, 0.31f);
            ImGui::TableHeadersRow();

            const float tableViewH = std::max(rowHeight, ImGui::GetContentRegionAvail().y);
            m_recipePicker.lastVisibleRowCount = std::max(1, static_cast<int>(tableViewH / rowHeight));

            if (filterChanged) {
                ImGui::SetScrollY(0.0f);
            }
            if (m_recipePicker.scrollToHighlight) {
                const float scrollY = ImGui::GetScrollY();
                const float targetTop = static_cast<float>(m_recipePicker.highlightRow) * rowHeight;
                const float targetBottom = targetTop + rowHeight;
                if (targetTop < scrollY) {
                    ImGui::SetScrollY(targetTop);
                } else if (targetBottom > scrollY + tableViewH) {
                    ImGui::SetScrollY(std::max(0.0f, targetBottom - tableViewH));
                }
                m_recipePicker.scrollToHighlight = false;
            }

            const bool tableHovered = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows);
            ImDrawList* dl = ImGui::GetWindowDrawList();

            struct PortChipLayout {
                ImTextureID icon = 0;
                bool hasIcon = false;
                std::string amountText;
                std::string chanceText;
                std::string tooltip;
                bool isSetup = false;
                float width = 0.0f;
            };

            auto measurePortChip = [&](const gamedata::RecipePort& p) {
                PortChipLayout chip;
                const std::string resId = p.res.value_or("");
                if (!resId.empty()) {
                    if (const Resource* res = gameData.findResource(resId)) {
                        chip.icon = IconCache::instance().getResourceIcon(m_iconPackageId, *res);
                        chip.hasIcon = true;
                    }
                }
                chip.amountText = gamedata::formatRecipePortAmount(gameData, p);
                if (!chip.hasIcon && p.resource_param.has_value() && !p.resource_param->empty()) {
                    chip.amountText = "? " + chip.amountText;
                }
                if (p.chance < 1.0 - 1e-6) {
                    chip.chanceText = numfmt::formatNumber(p.chance * 100.0, numfmt::DisplayPrecision::Auto) + "%";
                }
                chip.tooltip = buildRecipePortChipTooltip(gameData, p, chip.amountText);
                const float amtW = ImGui::CalcTextSize(chip.amountText.c_str()).x;
                const float chW = chip.chanceText.empty() ? 0.0f : (ImGui::CalcTextSize(chip.chanceText.c_str()).x + 3.0f);
                chip.width = 4.0f + (chip.hasIcon ? (chipIconSize + 3.0f) : 0.0f) + amtW + chW + 5.0f;
                return chip;
            };

            auto measureSetupChip = [&](const gamedata::SetupItem& s) {
                PortChipLayout chip;
                chip.isSetup = true;
                if (const Resource* res = gameData.findResource(s.resource)) {
                    chip.icon = IconCache::instance().getResourceIcon(m_iconPackageId, *res);
                    chip.hasIcon = true;
                }
                chip.amountText = "x" + numfmt::formatNumber(s.amount, numfmt::DisplayPrecision::Auto);
                chip.tooltip = buildSetupChipTooltip(gameData, s);
                const float amtW = ImGui::CalcTextSize(chip.amountText.c_str()).x;
                chip.width = 4.0f + (chip.hasIcon ? (chipIconSize + 3.0f) : 0.0f) + amtW + 5.0f;
                return chip;
            };

            auto drawChip = [&](const PortChipLayout& chip, float x, float midY) {
                const ImVec2 cMin(x, midY - chipH * 0.5f);
                const ImVec2 cMax(x + chip.width, midY + chipH * 0.5f);
                dl->AddRectFilled(cMin, cMax, chip.isSetup ? colSetupBg : colChipBg, 3.0f);
                dl->AddRect(cMin, cMax, chip.isSetup ? colSetupBorder : colChipBorder, 3.0f);
                float cx = x + 4.0f;
                if (chip.hasIcon) {
                    dl->AddImage(chip.icon,
                                 ImVec2(cx, midY - chipIconSize * 0.5f),
                                 ImVec2(cx + chipIconSize, midY + chipIconSize * 0.5f));
                    cx += chipIconSize + 3.0f;
                }
                dl->AddText(ImVec2(cx, midY - lineH * 0.5f), colTextPrimary, chip.amountText.c_str());
                if (!chip.chanceText.empty()) {
                    cx += ImGui::CalcTextSize(chip.amountText.c_str()).x + 3.0f;
                    dl->AddText(ImVec2(cx, midY - lineH * 0.5f), colChanceText, chip.chanceText.c_str());
                }
                if (tableHovered && ImGui::IsMouseHoveringRect(cMin, cMax)) {
                    hoveredTooltip = chip.tooltip;
                }
            };

            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            ImGuiListClipper clipper;
            clipper.Begin(matchCountInt, rowHeight);
            while (clipper.Step()) {
                for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                    const uint32_t recipeIdx = matchingIndices[static_cast<size_t>(row)];
                    if (recipeIdx >= gameData.recipes.size()) continue;
                    const Recipe& recipe = gameData.recipes[recipeIdx];
                    ++m_lastRecipePickerDrawnRows;

                    const bool isHighlighted = (row == m_recipePicker.highlightRow);
                    ImGui::PushID(static_cast<int>(recipeIdx));
                    ImGui::TableNextRow(ImGuiTableRowFlags_None, rowHeight);

                    // ---- Column 0: Full-row Selectable + Per-Craft Inputs & Setup ----
                    ImGui::TableNextColumn();
                    const ImVec2 col0Screen = ImGui::GetCursorScreenPos();
                    const float col0W = ImGui::GetContentRegionAvail().x;
                    if (ImGui::Selectable("##recipe_row", isHighlighted,
                                          ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowOverlap,
                                          ImVec2(0.0f, rowHeight))) {
                        confirmedRecipeIdx = recipeIdx;
                    }
                    if (isHighlighted) {
                        dl->AddRectFilled(
                            ImVec2(col0Screen.x - 6.0f, col0Screen.y + 2.0f),
                            ImVec2(col0Screen.x - 3.0f, col0Screen.y + rowHeight - 2.0f),
                            colRowAccent);
                    }

                    const float midY = col0Screen.y + rowHeight * 0.5f;
                    {
                        std::vector<PortChipLayout> inChips;
                        inChips.reserve(recipe.in.size());
                        for (const auto& p : recipe.in) {
                            inChips.push_back(measurePortChip(p));
                        }
                        std::vector<PortChipLayout> setupChips;
                        setupChips.reserve(recipe.setup.size());
                        for (const auto& s : recipe.setup) {
                            setupChips.push_back(measureSetupChip(s));
                        }

                        const float gap = 4.0f;
                        const float maxRight = col0Screen.x + col0W;
                        const float overflowReserve = 28.0f;
                        float cx = col0Screen.x;
                        size_t drawnIn = 0;
                        std::string overflowTip;

                        for (size_t i = 0; i < inChips.size(); ++i) {
                            const bool hasMore = (i + 1 < inChips.size()) || !setupChips.empty();
                            const float limit = hasMore ? (maxRight - overflowReserve) : maxRight;
                            if (cx > col0Screen.x && cx + inChips[i].width > limit) {
                                for (size_t k = i; k < inChips.size(); ++k) {
                                    if (!overflowTip.empty()) overflowTip += "\n";
                                    overflowTip += inChips[k].tooltip;
                                }
                                break;
                            }
                            drawChip(inChips[i], cx, midY);
                            cx += inChips[i].width + gap;
                            ++drawnIn;
                        }

                        size_t drawnSetup = 0;
                        if (!setupChips.empty() && drawnIn == inChips.size()) {
                            if (drawnIn > 0 && cx + 6.0f < maxRight - overflowReserve) {
                                dl->AddLine(ImVec2(cx + 1.0f, midY - chipH * 0.42f),
                                            ImVec2(cx + 1.0f, midY + chipH * 0.42f), colDivider, 1.0f);
                                cx += 6.0f;
                            }
                            for (size_t i = 0; i < setupChips.size(); ++i) {
                                const bool hasMore = (i + 1 < setupChips.size());
                                const float limit = hasMore ? (maxRight - overflowReserve) : maxRight;
                                if (cx > col0Screen.x && cx + setupChips[i].width > limit) {
                                    for (size_t k = i; k < setupChips.size(); ++k) {
                                        if (!overflowTip.empty()) overflowTip += "\n";
                                        overflowTip += setupChips[k].tooltip;
                                    }
                                    break;
                                }
                                drawChip(setupChips[i], cx, midY);
                                cx += setupChips[i].width + gap;
                                ++drawnSetup;
                            }
                        } else if (!setupChips.empty()) {
                            for (const auto& sc : setupChips) {
                                if (!overflowTip.empty()) overflowTip += "\n";
                                overflowTip += sc.tooltip;
                            }
                        }

                        const size_t hiddenCount = (inChips.size() - drawnIn) + (setupChips.size() - drawnSetup);
                        if (hiddenCount > 0) {
                            const std::string plusTxt = "+" + std::to_string(hiddenCount);
                            const float pw = ImGui::CalcTextSize(plusTxt.c_str()).x + 8.0f;
                            const ImVec2 pMin(cx, midY - chipH * 0.5f);
                            const ImVec2 pMax(std::min(maxRight, cx + pw), midY + chipH * 0.5f);
                            dl->AddRectFilled(pMin, pMax, colChipBg, 3.0f);
                            dl->AddRect(pMin, pMax, colChipBorder, 3.0f);
                            dl->AddText(ImVec2(pMin.x + 4.0f, midY - lineH * 0.5f), colTextMuted, plusTxt.c_str());
                            if (tableHovered && ImGui::IsMouseHoveringRect(pMin, pMax)) {
                                hoveredTooltip = overflowTip;
                            }
                        }
                    }

                    // ---- Column 1: Recipe Name + Visible-Row row_meta (Line 1), Machine(s) + Craft Time (Line 2) ----
                    ImGui::TableNextColumn();
                    const ImVec2 col1Screen = ImGui::GetCursorScreenPos();
                    const float col1W = ImGui::GetContentRegionAvail().x;
                    const float line1Y = col1Screen.y + std::max(3.0f, (rowHeight - (lineH * 2.0f + 4.0f)) * 0.5f);
                    const float line2Y = line1Y + lineH + 4.0f;

                    // Evaluate row_meta strictly for this visible row only!
                    const auto& rowMeta = m_recipeSearchState.evaluateVisibleRowMeta(
                        gameData, recipeIdx, &resolvedGlobals, globalsRevision);

                    // Layout Line 1 badges right-aligned so recipe name gets the remaining left space
                    const float badgesRightX = col1Screen.x + col1W;
                    struct MetaPillDraw {
                        std::string text;
                        std::string tip;
                        float w = 0.0f;
                    };
                    std::vector<MetaPillDraw> pills;
                    pills.reserve(rowMeta.size());
                    for (const auto& m : rowMeta) {
                        if (!m.visible || m.text.empty()) continue;
                        MetaPillDraw mp;
                        mp.text = m.text;
                        mp.tip = m.label.empty() ? m.text : (m.label + ": " + m.text);
                        mp.w = ImGui::CalcTextSize(mp.text.c_str()).x + 10.0f;
                        pills.push_back(std::move(mp));
                    }

                    const float maxPillsBudget = col1W * 0.52f;
                    float drawPillsX = badgesRightX;
                    for (auto it = pills.rbegin(); it != pills.rend(); ++it) {
                        if ((badgesRightX - (drawPillsX - it->w)) > maxPillsBudget && drawPillsX < badgesRightX) {
                            break;
                        }
                        drawPillsX -= it->w;
                        const ImVec2 bMin(drawPillsX, line1Y - 1.0f);
                        const ImVec2 bMax(drawPillsX + it->w, line1Y + lineH + 1.0f);
                        dl->AddRectFilled(bMin, bMax, colMetaBg, 3.0f);
                        dl->AddRect(bMin, bMax, colMetaBorder, 3.0f);
                        dl->AddText(ImVec2(drawPillsX + 5.0f, line1Y), colMetaText, it->text.c_str());
                        if (tableHovered && !it->tip.empty() && ImGui::IsMouseHoveringRect(bMin, bMax)) {
                            hoveredTooltip = it->tip;
                        }
                        drawPillsX -= 4.0f;
                    }

                    const float nameBudget = std::max(24.0f, drawPillsX - col1Screen.x - 4.0f);
                    const std::string dispName = truncateTextToWidth(recipe.name, nameBudget);
                    dl->AddText(ImVec2(col1Screen.x, line1Y), colTextPrimary, dispName.c_str());
                    if (tableHovered && dispName != recipe.name &&
                        ImGui::IsMouseHoveringRect(ImVec2(col1Screen.x, line1Y),
                                                   ImVec2(col1Screen.x + nameBudget, line1Y + lineH))) {
                        hoveredTooltip = recipe.name;
                    }

                    // Line 2: Compatible machine icons (selected machine first!) + primary machine name + "+N" + Per-Craft time
                    {
                        const std::string activeMachId = resolveSelectedPickerMachineId(recipe);
                        std::vector<const Machine*> compatMachines;
                        compatMachines.reserve(recipe.compatible_machine_ids.size());
                        for (uint32_t mIdx : m_recipeSearchIndex.recipeMachines(recipeIdx)) {
                            if (mIdx < gameData.machines.size() && visibility.isMachineVisible(mIdx)) {
                                compatMachines.push_back(&gameData.machines[mIdx]);
                            }
                        }
                        if (!activeMachId.empty()) {
                            for (size_t mi = 1; mi < compatMachines.size(); ++mi) {
                                if (compatMachines[mi]->id == activeMachId) {
                                    std::swap(compatMachines[0], compatMachines[mi]);
                                    break;
                                }
                            }
                        }

                        const std::string timeStr = gamedata::formatRecipeCraftTime(gameData, recipe);
                        const float timeW = ImGui::CalcTextSize(timeStr.c_str()).x;
                        const float timeX = col1Screen.x + col1W - timeW;
                        dl->AddText(ImVec2(timeX, line2Y), colTextMuted, timeStr.c_str());

                        float mx = col1Screen.x;
                        const float machMaxX = timeX - 8.0f;
                        const float machIconSize = std::min(15.0f, lineH);
                        const float machMidY = line2Y + lineH * 0.5f;
                        const size_t shownIcons = std::min<size_t>(compatMachines.size(), 3);
                        for (size_t mi = 0; mi < shownIcons; ++mi) {
                            if (mx + machIconSize > machMaxX) break;
                            ImTextureID mTex = IconCache::instance().getMachineIcon(m_iconPackageId, *compatMachines[mi]);
                            dl->AddImage(mTex,
                                         ImVec2(mx, machMidY - machIconSize * 0.5f),
                                         ImVec2(mx + machIconSize, machMidY + machIconSize * 0.5f));
                            mx += machIconSize + 3.0f;
                        }

                        std::string extraMachPill;
                        float extraPillW = 0.0f;
                        if (compatMachines.size() > 3) {
                            extraMachPill = "+" + std::to_string(compatMachines.size() - 3);
                            extraPillW = ImGui::CalcTextSize(extraMachPill.c_str()).x + 10.0f;
                        }

                        if (!compatMachines.empty()) {
                            const float nameRoom = std::max(0.0f, machMaxX - mx - (extraPillW > 0.0f ? (extraPillW + 4.0f) : 0.0f));
                            if (nameRoom > 16.0f) {
                                const std::string mLabel = truncateTextToWidth(compatMachines[0]->name, nameRoom);
                                dl->AddText(ImVec2(mx, line2Y), colTextMuted, mLabel.c_str());
                                mx += ImGui::CalcTextSize(mLabel.c_str()).x + 4.0f;
                            }
                            if (extraPillW > 0.0f && mx + extraPillW <= machMaxX + 2.0f) {
                                const ImVec2 eMin(mx, line2Y);
                                const ImVec2 eMax(mx + extraPillW, line2Y + lineH);
                                dl->AddRectFilled(eMin, eMax, colChipBg, 3.0f);
                                dl->AddRect(eMin, eMax, colChipBorder, 3.0f);
                                dl->AddText(ImVec2(mx + 4.0f, line2Y), colTextMuted, extraMachPill.c_str());
                            }
                            if (tableHovered && compatMachines.size() > 1 &&
                                ImGui::IsMouseHoveringRect(ImVec2(col1Screen.x, line2Y),
                                                           ImVec2(machMaxX, line2Y + lineH))) {
                                std::string tip = "Compatible machines:";
                                const size_t maxList = std::min<size_t>(compatMachines.size(), 12);
                                for (size_t mi = 0; mi < maxList; ++mi) {
                                    tip += "\n  - " + compatMachines[mi]->name;
                                }
                                if (compatMachines.size() > maxList) {
                                    tip += "\n  ...and " + std::to_string(compatMachines.size() - maxList) + " more";
                                }
                                hoveredTooltip = std::move(tip);
                            }
                        } else if (recipe.category.has_value() && !recipe.category->empty()) {
                            const std::string catLabel = truncateTextToWidth(*recipe.category, std::max(0.0f, machMaxX - mx));
                            dl->AddText(ImVec2(mx, line2Y), colTextMuted, catLabel.c_str());
                        }
                    }

                    // ---- Column 2: Per-Craft Outputs (Right-Aligned) ----
                    ImGui::TableNextColumn();
                    const ImVec2 col2Screen = ImGui::GetCursorScreenPos();
                    const float col2W = ImGui::GetContentRegionAvail().x;
                    {
                        std::vector<PortChipLayout> outChips;
                        outChips.reserve(recipe.out.size());
                        for (const auto& p : recipe.out) {
                            outChips.push_back(measurePortChip(p));
                        }

                        const float gap = 4.0f;
                        const float overflowReserve = 28.0f;
                        std::vector<size_t> fitIndices;
                        fitIndices.reserve(outChips.size());
                        float usedW = 0.0f;
                        std::string overflowTip;

                        for (size_t i = 0; i < outChips.size(); ++i) {
                            const float nextW = usedW + (fitIndices.empty() ? 0.0f : gap) + outChips[i].width;
                            const bool hasMore = (i + 1 < outChips.size());
                            const float limit = hasMore ? (col2W - overflowReserve) : col2W;
                            if (!fitIndices.empty() && nextW > limit) {
                                for (size_t k = i; k < outChips.size(); ++k) {
                                    if (!overflowTip.empty()) overflowTip += "\n";
                                    overflowTip += outChips[k].tooltip;
                                }
                                break;
                            }
                            fitIndices.push_back(i);
                            usedW = nextW;
                        }

                        const size_t hiddenCount = outChips.size() - fitIndices.size();
                        std::string plusTxt;
                        float plusW = 0.0f;
                        if (hiddenCount > 0) {
                            plusTxt = "+" + std::to_string(hiddenCount);
                            plusW = ImGui::CalcTextSize(plusTxt.c_str()).x + 8.0f;
                            usedW += (fitIndices.empty() ? 0.0f : gap) + plusW;
                        }

                        float ox = col2Screen.x + std::max(0.0f, col2W - usedW);
                        for (size_t idx : fitIndices) {
                            drawChip(outChips[idx], ox, midY);
                            ox += outChips[idx].width + gap;
                        }
                        if (hiddenCount > 0) {
                            const ImVec2 pMin(ox, midY - chipH * 0.5f);
                            const ImVec2 pMax(std::min(col2Screen.x + col2W, ox + plusW), midY + chipH * 0.5f);
                            dl->AddRectFilled(pMin, pMax, colChipBg, 3.0f);
                            dl->AddRect(pMin, pMax, colChipBorder, 3.0f);
                            dl->AddText(ImVec2(pMin.x + 4.0f, midY - lineH * 0.5f), colTextMuted, plusTxt.c_str());
                            if (tableHovered && ImGui::IsMouseHoveringRect(pMin, pMax)) {
                                hoveredTooltip = overflowTip;
                            }
                        }
                    }

                    ImGui::PopID();
                }
            }
            ImGui::PopItemFlag();
            ImGui::EndTable();
        }
        ImGui::PopStyleVar();
    }

    if (!hoveredTooltip.empty()) {
        ImGui::BeginTooltip();
        ImGui::PushTextWrapPos(360.0f);
        ImGui::TextUnformatted(hoveredTooltip.c_str());
        ImGui::PopTextWrapPos();
        ImGui::EndTooltip();
    }

    if (confirmedRecipeIdx.has_value() && *confirmedRecipeIdx < gameData.recipes.size()) {
        confirmRecipeSelection(
            gameData.recipes[*confirmedRecipeIdx],
            hasActiveContext,
            portResourceKey,
            portIsInput);
    }

    ImGui::EndPopup();
}

bool FactoryNodeEditor::hasPendingParamEdit() const {
    if (!m_activeParamEdit.active || !m_activeParamEdit.dirty) {
        return false;
    }
    if (m_activeParamEdit.isFormulaMode) {
        return m_activeParamEdit.originalFormula != m_activeParamEdit.currentFormula;
    }
    return !m_activeParamEdit.originalStoredValue.has_value() ||
           *m_activeParamEdit.originalStoredValue != m_activeParamEdit.currentValue;
}

bool FactoryNodeEditor::hasPendingPinConstraintEdit() const {
    if (!m_isContextMenuInitialized || !m_contextPinEdited || !m_contextPinCurrentValid) {
        return false;
    }
    const gamedata::RateUnit activeUnit = m_graph->getRateUnit();
    return (m_contextPinCurrentExpr != m_contextPinOriginalExpr) ||
           (!m_contextPinCurrentExpr.empty() && activeUnit != m_contextPinOriginalUnit);
}

bool FactoryNodeEditor::hasPendingMachineConstraintEdit() const {
    if (!m_isMachineConstraintPopoverInitialized || !m_machineConstraintEdited || !m_machineConstraintCurrentValid) {
        return false;
    }
    return m_machineConstraintCurrentExpr != m_machineConstraintOriginalExpr;
}

void FactoryNodeEditor::revertActiveParamEdit() {
    if (!m_activeParamEdit.active) {
        return;
    }
    ActiveParamEdit pending = std::move(m_activeParamEdit);
    m_activeParamEdit = ActiveParamEdit{};
    if (!pending.dirty) {
        return;
    }
    if (pending.isFormulaMode) {
        if (pending.isGlobal) {
            applyLiveGlobalFormula(pending.paramId, pending.originalFormula);
        } else {
            applyLiveParamFormula(pending.nodeId, pending.paramId, pending.originalFormula);
        }
    } else if (pending.originalStoredValue.has_value()) {
        if (pending.isGlobal) {
            applyLiveGlobalValue(pending.paramId, *pending.originalStoredValue);
        } else {
            applyLiveParamValue(pending.nodeId, pending.paramId, *pending.originalStoredValue);
        }
    }
}

void FactoryNodeEditor::commitActiveParamEdit() {
    if (!m_activeParamEdit.active) {
        return;
    }
    ActiveParamEdit pending = std::move(m_activeParamEdit);
    m_activeParamEdit = ActiveParamEdit{};
    m_paramMathSession.edited = false;

    if (!pending.dirty) {
        return;
    }

    if (pending.isFormulaMode) {
        const bool changedFromOriginal = (pending.originalFormula != pending.currentFormula);
        if (pending.isGlobal) {
            if (!m_graph->getGameData().findGlobal(pending.paramId)) {
                return;
            }
            if (changedFromOriginal) {
                executeCommand(SetGlobalParamCommand::forFormula(
                    pending.paramId, pending.originalFormula, pending.currentFormula));
            } else if (m_graph->getNodes().size() >= 1000) {
                runSolve(/*updateDebugTiming=*/false);
            }
            return;
        }
        if (!m_graph->getNode(pending.nodeId)) {
            return;
        }
        if (changedFromOriginal) {
            executeCommand(ChangeNodeParamCommand::forFormula(
                pending.nodeId, pending.paramId, pending.originalFormula, pending.currentFormula));
        } else if (m_graph->getNodes().size() >= 1000) {
            runSolve(/*updateDebugTiming=*/false);
        }
        return;
    }

    const bool changedFromOriginal =
        !pending.originalStoredValue.has_value() ||
        (*pending.originalStoredValue != pending.currentValue);

    if (pending.isGlobal) {
        if (!m_graph->getGameData().findGlobal(pending.paramId)) {
            return;
        }
        if (changedFromOriginal) {
            executeCommand(std::make_unique<SetGlobalParamCommand>(
                pending.paramId,
                pending.originalStoredValue,
                pending.currentValue));
        } else if (m_graph->getNodes().size() >= 1000) {
            runSolve(/*updateDebugTiming=*/false);
        }
        return;
    }

    Node* node = m_graph->getNode(pending.nodeId);
    if (!node) {
        return;
    }

    if (changedFromOriginal) {
        executeCommand(std::make_unique<ChangeNodeParamCommand>(
            pending.nodeId,
            pending.paramId,
            pending.originalStoredValue,
            pending.currentValue));
    } else if (m_graph->getNodes().size() >= 1000) {
        runSolve(/*updateDebugTiming=*/false);
    }
}

void FactoryNodeEditor::commitActivePinConstraintEdit() {
    if (!hasPendingPinConstraintEdit()) {
        return;
    }
    const std::string originalExpr = m_contextPinOriginalExpr;
    const gamedata::RateUnit originalUnit = m_contextPinOriginalUnit;
    const std::string currentExpr = m_contextPinCurrentExpr;
    const gamedata::RateUnit currentUnit = m_graph->getRateUnit();
    m_contextPinOriginalExpr = currentExpr;
    m_contextPinOriginalUnit = currentUnit;
    m_contextPinEdited = false;
    m_pinMathSession.edited = false;
    if (auto port = m_graph->getPort(IdUtils::fromPinId(m_contextPinId))) {
        executeCommand(std::make_unique<SetPortConstraintCommand>(
            port->id, originalExpr, originalUnit, currentExpr, currentUnit));
    }
}

void FactoryNodeEditor::commitActiveMachineConstraintEdit() {
    if (!hasPendingMachineConstraintEdit()) {
        return;
    }
    const std::string originalExpr = m_machineConstraintOriginalExpr;
    const std::string currentExpr = m_machineConstraintCurrentExpr;
    m_machineConstraintOriginalExpr = currentExpr;
    m_machineConstraintEdited = false;
    m_machineMathSession.edited = false;
    if (auto node = m_graph->getNode(m_machineConstraintNodeId)) {
        executeCommand(std::make_unique<SetNodeMachineConstraintCommand>(
            node->id, originalExpr, currentExpr));
    }
}

void FactoryNodeEditor::commitPendingEdits() {
    commitActiveParamEdit();
    commitActivePinConstraintEdit();
    commitActiveMachineConstraintEdit();
}

void FactoryNodeEditor::commitActiveGlobalParamEdit() {
    if (m_activeParamEdit.active && m_activeParamEdit.isGlobal) {
        commitActiveParamEdit();
    }
}

void FactoryNodeEditor::applyLiveParamValue(
    uint64_t nodeId,
    const std::string& paramId,
    const gamedata::ParamValue& value) {
    if (!m_graph->setNodeParam(nodeId, paramId, value)) {
        return;
    }
    if (m_graph->getNodes().size() < 1000) {
        runSolve(/*updateDebugTiming=*/false);
    }
}

void FactoryNodeEditor::applyLiveGlobalValue(
    const std::string& paramId,
    const gamedata::ParamValue& value) {
    if (!m_graph->setGlobalParam(paramId, value)) {
        return;
    }
    if (m_graph->getNodes().size() < 1000) {
        runSolve(/*updateDebugTiming=*/false);
    }
}

void FactoryNodeEditor::applyLiveParamFormula(
    uint64_t nodeId,
    const std::string& paramId,
    const std::optional<std::string>& formula) {
    if (!m_graph->setNodeParamExpr(nodeId, paramId, formula)) {
        return;
    }
    if (m_graph->getNodes().size() < 1000) {
        runSolve(/*updateDebugTiming=*/false);
    }
}

void FactoryNodeEditor::applyLiveGlobalFormula(
    const std::string& paramId,
    const std::optional<std::string>& formula) {
    if (!m_graph->setGlobalParamExpr(paramId, formula)) {
        return;
    }
    if (m_graph->getNodes().size() < 1000) {
        runSolve(/*updateDebugTiming=*/false);
    }
}

void FactoryNodeEditor::executeParamChangeCommand(
    uint64_t nodeId,
    const std::string& paramId,
    const gamedata::ParamValue& newValue) {
    commitActiveParamEdit();
    Node* node = m_graph->getNode(nodeId);
    if (!node) {
        return;
    }
    std::optional<gamedata::ParamValue> oldRaw;
    if (auto it = node->params.find(paramId); it != node->params.end()) {
        oldRaw = it->second;
    }
    if (!oldRaw.has_value() || *oldRaw != newValue) {
        executeCommand(std::make_unique<ChangeNodeParamCommand>(
            nodeId, paramId, oldRaw, newValue));
    }
}

void FactoryNodeEditor::executeGlobalChangeCommand(
    const std::string& paramId,
    const gamedata::ParamValue& newValue) {
    commitActiveParamEdit();
    if (!m_graph->getGameData().findGlobal(paramId)) {
        return;
    }
    std::optional<gamedata::ParamValue> oldRaw;
    const auto& globals = m_graph->getGlobals();
    if (auto it = globals.find(paramId); it != globals.end()) {
        oldRaw = it->second;
    }
    if (!oldRaw.has_value() || *oldRaw != newValue) {
        executeCommand(std::make_unique<SetGlobalParamCommand>(
            paramId, oldRaw, newValue));
    }
}

void FactoryNodeEditor::executeParamFormulaCommand(
    uint64_t nodeId,
    const std::string& paramId,
    const std::optional<std::string>& newFormula) {
    commitActiveParamEdit();
    if (!m_graph->getNode(nodeId)) {
        return;
    }
    const std::optional<std::string> oldFormula = m_graph->getNodeParamExpr(nodeId, paramId);
    if (oldFormula != newFormula) {
        executeCommand(ChangeNodeParamCommand::forFormula(nodeId, paramId, oldFormula, newFormula));
    }
}

void FactoryNodeEditor::executeGlobalFormulaCommand(
    const std::string& paramId,
    const std::optional<std::string>& newFormula) {
    commitActiveParamEdit();
    if (!m_graph->getGameData().findGlobal(paramId)) {
        return;
    }
    const std::optional<std::string> oldFormula = m_graph->getGlobalParamExpr(paramId);
    if (oldFormula != newFormula) {
        executeCommand(SetGlobalParamCommand::forFormula(paramId, oldFormula, newFormula));
    }
}

void FactoryNodeEditor::resetProjectGlobals() {
    commitActiveParamEdit();
    const auto& gameData = m_graph->getGameData();
    const auto& storedGlobals = m_graph->getGlobals();
    const auto& storedExprs = m_graph->getGlobalExprs();
    auto cmd = std::make_unique<CompositeCommand>(
        "Reset Project Globals", CommandFlags{true, false});
    for (const auto& gdef : gameData.globals) {
        auto valIt = storedGlobals.find(gdef.id);
        auto exprIt = storedExprs.find(gdef.id);
        if (valIt != storedGlobals.end() || exprIt != storedExprs.end()) {
            std::optional<gamedata::ParamValue> oldVal =
                (valIt != storedGlobals.end()) ? std::optional<gamedata::ParamValue>(valIt->second) : std::nullopt;
            std::optional<std::string> oldExpr =
                (exprIt != storedExprs.end()) ? std::optional<std::string>(exprIt->second) : std::nullopt;
            cmd->addCommand(SetGlobalParamCommand::createClear(
                gdef.id, std::move(oldVal), std::move(oldExpr)));
        }
    }
    executeCommand(std::move(cmd));
}

namespace {

void handleHoverTooltipText(
    const std::string& tooltip,
    std::string* hoveredTooltipOut,
    bool inNodeBody) {
    if (!ImGui::IsItemHovered() || tooltip.empty()) {
        return;
    }
    if (inNodeBody) {
        if (hoveredTooltipOut) {
            *hoveredTooltipOut = tooltip;
        }
    } else {
        ImGui::SetTooltip("%s", tooltip.c_str());
    }
}

void handleHoverParamTooltip(
    const gamedata::ParameterDef& pdef,
    std::string* hoveredTooltipOut,
    bool inNodeBody) {
    handleHoverTooltipText(pdef.tooltip, hoveredTooltipOut, inNodeBody);
}

template <typename OnSelectFn>
void renderChoiceListItems(
    const GameData& gameData,
    std::string_view iconPackageId,
    const gamedata::ParameterDef& pdef,
    const gamedata::EvaluatedParamUi& ui,
    const gamedata::ParamValue& currentVal,
    bool closePopupOnSelect,
    OnSelectFn&& onSelect) {
    std::optional<std::string> curKey = currentVal.isString()
        ? std::optional<std::string>(currentVal.asString())
        : std::nullopt;

    if (pdef.allow_none) {
        bool isNoneSelected = !curKey.has_value();
        if (ImGui::Selectable("(None)", isNoneSelected)) {
            if (!isNoneSelected) {
                onSelect(gamedata::ParamValue::null());
            }
            if (closePopupOnSelect) {
                ImGui::CloseCurrentPopup();
            }
        }
        if (isNoneSelected) {
            ImGui::SetItemDefaultFocus();
        }
    }

    if (pdef.type == gamedata::ParameterType::Enum) {
        const gamedata::OptionSet* os = gameData.findOptionSet(pdef.option_set);
        if (ui.allowed_options.empty() && !pdef.allow_none) {
            ImGui::TextDisabled("(No allowed options)");
        }
        const float iconSz = ImGui::GetFontSize();
        int selectedIdx = -1;
        if (curKey.has_value()) {
            for (size_t i = 0; i < ui.allowed_options.size(); ++i) {
                if (ui.allowed_options[i] == *curKey) {
                    selectedIdx = static_cast<int>(i);
                    break;
                }
            }
        }
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(ui.allowed_options.size()));
        if (selectedIdx >= 0) {
            clipper.IncludeItemByIndex(selectedIdx);
        }
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                const std::string& key = ui.allowed_options[static_cast<size_t>(i)];
                bool selected = curKey.has_value() && (*curKey == key);
                std::string disp = getOptionDisplayLabel(os, key);
                ImGui::PushID(key.c_str());
                bool rowHovered = false;
                if (ImTextureID optTex = IconCache::instance().getOptionIconIfReady(
                        iconPackageId, pdef.option_set, key);
                    optTex != 0) {
                    ImGui::Image(optTex, ImVec2(iconSz, iconSz));
                    rowHovered |= ImGui::IsItemHovered();
                    ImGui::SameLine();
                }
                if (ImGui::Selectable(disp.c_str(), selected)) {
                    if (!selected) {
                        onSelect(gamedata::ParamValue::string(key));
                    }
                    if (closePopupOnSelect) {
                        ImGui::CloseCurrentPopup();
                    }
                }
                rowHovered |= ImGui::IsItemHovered();
                if (rowHovered && os) {
                    if (const auto* optDef = os->findOption(key); optDef && !optDef->tooltip.empty()) {
                        ImGui::SetTooltip("%s", optDef->tooltip.c_str());
                    }
                }
                if (selected) {
                    ImGui::SetItemDefaultFocus();
                }
                ImGui::PopID();
            }
        }
    } else if (pdef.type == gamedata::ParameterType::ResourceChoice) {
        if (ui.allowed_resources.empty() && !pdef.allow_none) {
            ImGui::TextDisabled("(No allowed resources)");
        }
        const float iconSz = ImGui::GetFontSize();
        int selectedIdx = -1;
        if (curKey.has_value()) {
            for (size_t i = 0; i < ui.allowed_resources.size(); ++i) {
                if (ui.allowed_resources[i] == *curKey) {
                    selectedIdx = static_cast<int>(i);
                    break;
                }
            }
        }
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(ui.allowed_resources.size()));
        if (selectedIdx >= 0) {
            clipper.IncludeItemByIndex(selectedIdx);
        }
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                const std::string& resId = ui.allowed_resources[static_cast<size_t>(i)];
                bool selected = curKey.has_value() && (*curKey == resId);
                const Resource* res = gameData.findResource(resId);
                std::string disp = getResourceDisplayName(gameData, resId);
                ImGui::PushID(resId.c_str());
                if (res) {
                    ImTextureID resTex = IconCache::instance().getResourceIcon(iconPackageId, *res);
                    if (resTex != 0) {
                        ImGui::Image(resTex, ImVec2(iconSz, iconSz));
                        ImGui::SameLine();
                    }
                }
                if (ImGui::Selectable(disp.c_str(), selected)) {
                    if (!selected) {
                        onSelect(gamedata::ParamValue::string(resId));
                    }
                    if (closePopupOnSelect) {
                        ImGui::CloseCurrentPopup();
                    }
                }
                if (selected) {
                    ImGui::SetItemDefaultFocus();
                }
                ImGui::PopID();
            }
        }
    }
}

template <typename OnSelectFn>
void renderSlotListItems(
    const GameData& gameData,
    std::string_view iconPackageId,
    const gamedata::ParameterDef& pdef,
    const gamedata::EvaluatedParamUi& ui,
    const gamedata::ParamValue::SlotsArray& curSlots,
    size_t slotIdx,
    OnSelectFn&& onSelect) {
    if (slotIdx >= curSlots.size()) {
        return;
    }
    const gamedata::OptionSet* os = gameData.findOptionSet(pdef.option_set);
    const std::optional<std::string>& curKey = curSlots[slotIdx];

    if (pdef.allow_empty) {
        bool isEmptySelected = !curKey.has_value() || curKey->empty();
        if (ImGui::Selectable("(Empty)", isEmptySelected)) {
            if (!isEmptySelected) {
                gamedata::ParamValue::SlotsArray next = curSlots;
                next[slotIdx] = std::nullopt;
                onSelect(gamedata::ParamValue::slots(std::move(next)));
            }
            ImGui::CloseCurrentPopup();
        }
        if (isEmptySelected) {
            ImGui::SetItemDefaultFocus();
        }
    }

    if (ui.allowed_options.empty() && !pdef.allow_empty) {
        ImGui::TextDisabled("(No allowed options)");
    }
    const float iconSz = ImGui::GetFontSize();
    int selectedIdx = -1;
    if (curKey.has_value()) {
        for (size_t i = 0; i < ui.allowed_options.size(); ++i) {
            if (ui.allowed_options[i] == *curKey) {
                selectedIdx = static_cast<int>(i);
                break;
            }
        }
    }
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(ui.allowed_options.size()));
    if (selectedIdx >= 0) {
        clipper.IncludeItemByIndex(selectedIdx);
    }
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const std::string& key = ui.allowed_options[static_cast<size_t>(i)];
            bool selected = curKey.has_value() && (*curKey == key);
            std::string disp = getOptionDisplayLabel(os, key);
            ImGui::PushID(key.c_str());
            bool rowHovered = false;
            if (ImTextureID optTex = IconCache::instance().getOptionIconIfReady(
                    iconPackageId, pdef.option_set, key);
                optTex != 0) {
                ImGui::Image(optTex, ImVec2(iconSz, iconSz));
                rowHovered |= ImGui::IsItemHovered();
                ImGui::SameLine();
            }
            if (ImGui::Selectable(disp.c_str(), selected)) {
                if (!selected) {
                    gamedata::ParamValue::SlotsArray next = curSlots;
                    next[slotIdx] = key;
                    onSelect(gamedata::ParamValue::slots(std::move(next)));
                }
                ImGui::CloseCurrentPopup();
            }
            rowHovered |= ImGui::IsItemHovered();
            if (rowHovered && os) {
                if (const auto* optDef = os->findOption(key); optDef && !optDef->tooltip.empty()) {
                    ImGui::SetTooltip("%s", optDef->tooltip.c_str());
                }
            }
            if (selected) {
                ImGui::SetItemDefaultFocus();
            }
            ImGui::PopID();
        }
    }
}

} // namespace

void FactoryNodeEditor::drawNodeParameters(
    uint64_t nodeId,
    bool onlyBodyPlacement,
    bool inNodeBody,
    float itemWidth,
    std::string* hoveredTooltipOut) {
    Node* node = m_graph->getNode(nodeId);
    if (!node || node->is_unresolved) {
        return;
    }

    const auto& gameData = m_graph->getGameData();
    const gamedata::NodeEval* eval = m_graph->getNodeEval(nodeId);
    std::vector<const gamedata::ParameterDef*> allDefs = collectProfileParamDefs(gameData, *node);

    struct VisibleParamEntry {
        const gamedata::ParameterDef* def;
        gamedata::EvaluatedParamUi ui;
    };

    std::vector<VisibleParamEntry> visibleParams;
    for (const auto* pdef : allDefs) {
        if (onlyBodyPlacement && pdef->ui.placement != gamedata::UiPlacement::Body) {
            continue;
        }
        gamedata::EvaluatedParamUi ui = resolveEffectiveParamUi(gameData, eval, *pdef);
        if (!ui.visible) {
            continue;
        }
        visibleParams.push_back(VisibleParamEntry{pdef, std::move(ui)});
    }

    if (visibleParams.empty()) {
        if (!inNodeBody && !onlyBodyPlacement) {
            ImGui::TextDisabled("No visible parameters.");
        }
        return;
    }

    if (onlyBodyPlacement) {
        for (const auto& vp : visibleParams) {
            Node* curNode = m_graph->getNode(nodeId);
            if (!curNode) break;
            drawSingleParameterWidget(*curNode, *vp.def, vp.ui, inNodeBody, itemWidth, hoveredTooltipOut);
        }
        return;
    }

    // Group parameters by ui.group in first-appearance order
    std::vector<std::string> groupOrder;
    std::unordered_map<std::string, std::vector<size_t>> groupedIndices;
    for (size_t i = 0; i < visibleParams.size(); ++i) {
        const std::string& grp = visibleParams[i].def->ui.group;
        if (!groupedIndices.contains(grp)) {
            groupOrder.push_back(grp);
        }
        groupedIndices[grp].push_back(i);
    }

    for (size_t gi = 0; gi < groupOrder.size(); ++gi) {
        const std::string& grp = groupOrder[gi];
        if (!grp.empty()) {
            if (gi > 0) {
                ImGui::Spacing();
            }
            ImGui::TextDisabled("%s", grp.c_str());
            ImGui::Separator();
        }
        for (size_t idx : groupedIndices[grp]) {
            Node* curNode = m_graph->getNode(nodeId);
            if (!curNode) return;
            drawSingleParameterWidget(*curNode, *visibleParams[idx].def, visibleParams[idx].ui,
                                      inNodeBody, itemWidth, hoveredTooltipOut);
        }
    }
}

void FactoryNodeEditor::drawSingleParameterWidget(
    const Node& node,
    const gamedata::ParameterDef& pdef,
    const gamedata::EvaluatedParamUi& rawUi,
    bool inNodeBody,
    float itemWidth,
    std::string* hoveredTooltipOut) {
    drawParameterWidget(false, node.id, pdef, rawUi, inNodeBody, itemWidth, hoveredTooltipOut);
}

void FactoryNodeEditor::drawParameterWidget(
    bool isGlobal,
    uint64_t nodeId,
    const gamedata::ParameterDef& pdef,
    const gamedata::EvaluatedParamUi& rawUi,
    bool inNodeBody,
    float itemWidth,
    std::string* hoveredTooltipOut) {
    const Node* node = nullptr;
    const gamedata::NodeEval* eval = nullptr;
    if (!isGlobal) {
        node = m_graph->getNode(nodeId);
        if (!node) {
            return;
        }
        eval = m_graph->getNodeEval(nodeId);
    }

    ImGui::PushID(pdef.id.c_str());
    gamedata::EvaluatedParamUi ui = rawUi;
    if (ui.has_min && ui.has_max && ui.min_val > ui.max_val) {
        ui.has_min = false;
        ui.has_max = false;
        ui.min_val = 0.0;
        ui.max_val = 0.0;
    }
    const auto& gameData = m_graph->getGameData();
    gamedata::ParamValue currentVal = isGlobal
        ? resolveEffectiveGlobalValue(*m_graph, pdef)
        : resolveEffectiveParamValue(*node, eval, pdef);

    const bool hasBounded = ui.has_min && ui.has_max && (ui.min_val < ui.max_val);
    const gamedata::UiWidget widget = normalizeWidgetForType(pdef.type, pdef.ui.widget, hasBounded);
    const std::string baseLabel = pdef.label.empty() ? pdef.id : pdef.label;
    const std::string fullLabel = pdef.unit.empty() ? baseLabel : (baseLabel + " (" + pdef.unit + ")");

    auto lookupStoredOriginal = [&]() -> std::optional<gamedata::ParamValue> {
        if (isGlobal) {
            const auto& globals = m_graph->getGlobals();
            if (auto it = globals.find(pdef.id); it != globals.end()) {
                return it->second;
            }
            return std::nullopt;
        }
        if (const Node* n = m_graph->getNode(nodeId)) {
            if (auto it = n->params.find(pdef.id); it != n->params.end()) {
                return it->second;
            }
        }
        return std::nullopt;
    };

    auto isSameActiveEdit = [&]() -> bool {
        return m_activeParamEdit.active &&
               m_activeParamEdit.isGlobal == isGlobal &&
               (isGlobal || m_activeParamEdit.nodeId == nodeId) &&
               m_activeParamEdit.paramId == pdef.id;
    };

    auto applyLive = [&](const gamedata::ParamValue& v) {
        if (isGlobal) {
            applyLiveGlobalValue(pdef.id, v);
        } else {
            applyLiveParamValue(nodeId, pdef.id, v);
        }
    };

    auto commitDiscrete = [&](const gamedata::ParamValue& v) {
        if (isGlobal) {
            executeGlobalChangeCommand(pdef.id, v);
        } else {
            executeParamChangeCommand(nodeId, pdef.id, v);
        }
    };

    auto lookupStoredFormula = [&]() -> std::optional<std::string> {
        if (isGlobal) {
            return m_graph->getGlobalParamExpr(pdef.id);
        }
        return m_graph->getNodeParamExpr(nodeId, pdef.id);
    };

    auto applyLiveFormula = [&](const std::optional<std::string>& formula) {
        if (isGlobal) {
            applyLiveGlobalFormula(pdef.id, formula);
        } else {
            applyLiveParamFormula(nodeId, pdef.id, formula);
        }
    };

    auto commitDiscreteFormula = [&](const std::string& formula) {
        if (isGlobal) {
            executeGlobalFormulaCommand(pdef.id, formula);
        } else {
            executeParamFormulaCommand(nodeId, pdef.id, formula);
        }
    };

    auto handleMathScalarResult = [&](const MathScalarWidgetResult& wres) {
        if (inNodeBody && hoveredTooltipOut && !wres.hovered_tooltip.empty()) {
            *hoveredTooltipOut = wres.hovered_tooltip;
        }
        if (wres.discrete_commit) {
            commitDiscreteFormula(wres.formula);
            return;
        }
        if (wres.activated) {
            if (m_activeParamEdit.active && !isSameActiveEdit()) {
                commitActiveParamEdit();
            }
            if (!m_activeParamEdit.active) {
                m_activeParamEdit.active = true;
                m_activeParamEdit.isGlobal = isGlobal;
                m_activeParamEdit.isFormulaMode = true;
                m_activeParamEdit.nodeId = isGlobal ? 0 : nodeId;
                m_activeParamEdit.paramId = pdef.id;
                m_activeParamEdit.originalStoredValue = lookupStoredOriginal();
                m_activeParamEdit.originalFormula = lookupStoredFormula();
                m_activeParamEdit.currentFormula = m_activeParamEdit.originalFormula;
                m_activeParamEdit.currentValue = currentVal;
                m_activeParamEdit.dirty = false;
            }
        }
        if (wres.live_changed) {
            if (!isSameActiveEdit()) {
                if (m_activeParamEdit.active) {
                    commitActiveParamEdit();
                }
                m_activeParamEdit.active = true;
                m_activeParamEdit.isGlobal = isGlobal;
                m_activeParamEdit.isFormulaMode = true;
                m_activeParamEdit.nodeId = isGlobal ? 0 : nodeId;
                m_activeParamEdit.paramId = pdef.id;
                m_activeParamEdit.originalStoredValue = lookupStoredOriginal();
                m_activeParamEdit.originalFormula = lookupStoredFormula();
            }
            m_activeParamEdit.currentFormula = wres.formula;
            m_activeParamEdit.currentValue = gamedata::ParamValue::number(wres.value);
            m_activeParamEdit.dirty = true;
            applyLiveFormula(wres.formula);
        }
        if (wres.cancelled) {
            if (isSameActiveEdit()) {
                revertActiveParamEdit();
            }
        } else if (wres.committed) {
            if (!isSameActiveEdit()) {
                commitDiscreteFormula(wres.formula);
            } else {
                m_activeParamEdit.currentFormula = wres.formula;
                m_activeParamEdit.currentValue = gamedata::ParamValue::number(wres.value);
                m_activeParamEdit.dirty = true;
                commitActiveParamEdit();
            }
        } else if (wres.deactivated && isSameActiveEdit() && !m_activeParamEdit.dirty) {
            m_activeParamEdit = ActiveParamEdit{};
        }
    };

    switch (pdef.type) {
        case gamedata::ParameterType::Number: {
            ImGui::TextUnformatted(inNodeBody ? baseLabel.c_str() : fullLabel.c_str());
            handleHoverParamTooltip(pdef, hoveredTooltipOut, inNodeBody);

            const double fallbackVal = (currentVal.isNumber() && std::isfinite(currentVal.asNumber()))
                ? expr::normalizeZero(currentVal.asNumber())
                : 0.0;
            double val = fallbackVal;
            if (ui.has_min && val < ui.min_val) val = ui.min_val;
            if (ui.has_max && val > ui.max_val) val = ui.max_val;

            std::string fmt = sanitizeScalarFormat(pdef.ui.format.empty() ? "%.4g" : pdef.ui.format, false, false);
            double stepVal = (pdef.has_step && pdef.step > 0.0) ? pdef.step : 1.0;
            float dragSpeed = 0.25f;
            if (hasBounded) {
                dragSpeed = std::clamp(static_cast<float>((ui.max_val - ui.min_val) * 0.004), 0.001f, 1.0f);
                if (pdef.has_step && pdef.step >= dragSpeed && pdef.step <= (ui.max_val - ui.min_val) * 0.25) {
                    dragSpeed = static_cast<float>(pdef.step);
                }
            } else if (pdef.has_step && pdef.step > 0.0) {
                dragSpeed = static_cast<float>(pdef.step);
            }

            const std::optional<std::string> storedFormula = lookupStoredFormula();
            const std::string storedError = isGlobal
                ? m_graph->getGlobalParamExprError(pdef.id)
                : m_graph->getNodeParamExprError(nodeId, pdef.id);

            MathScalarWidgetConfig scfg;
            scfg.label = "##val";
            scfg.widget = widget;
            scfg.is_int = false;
            scfg.width = itemWidth;
            scfg.current_value = val;
            scfg.has_stored_formula = storedFormula.has_value();
            scfg.stored_formula = storedFormula.value_or("");
            scfg.stored_error = storedError;
            scfg.has_min = ui.has_min;
            scfg.has_max = ui.has_max;
            scfg.min_val = ui.min_val;
            scfg.max_val = ui.max_val;
            scfg.step = stepVal;
            scfg.drag_speed = dragSpeed;
            scfg.display_format = fmt;
            scfg.unit_suffix = pdef.unit;
            scfg.display_precision = m_graph->getDisplayPrecision();
            scfg.base_tooltip = pdef.tooltip;
            scfg.in_node_body = inNodeBody;

            handleMathScalarResult(drawMathScalarWidget(m_paramMathSession, scfg));
            break;
        }

        case gamedata::ParameterType::Int: {
            ImGui::TextUnformatted(inNodeBody ? baseLabel.c_str() : fullLabel.c_str());
            handleHoverParamTooltip(pdef, hoveredTooltipOut, inNodeBody);

            int64_t val64 = currentVal.isNumber() ? std::llround(currentVal.asNumber()) : 0;
            const int64_t min64 = ui.has_min ? std::llround(ui.min_val) : std::numeric_limits<int64_t>::min();
            const int64_t max64 = ui.has_max ? std::llround(ui.max_val) : std::numeric_limits<int64_t>::max();
            val64 = std::clamp(val64, min64, max64);
            const int64_t step64 = (pdef.has_step && pdef.step >= 1.0)
                ? std::max<int64_t>(1, std::llround(pdef.step))
                : 1;

            constexpr int64_t kI32Min = std::numeric_limits<int32_t>::min();
            constexpr int64_t kI32Max = std::numeric_limits<int32_t>::max();
            const bool useS32 = (val64 >= kI32Min && val64 <= kI32Max) &&
                                (!ui.has_min || min64 >= kI32Min) &&
                                (!ui.has_max || max64 <= kI32Max);
            std::string fmt = sanitizeScalarFormat(pdef.ui.format, true, !useS32);

            const std::optional<std::string> storedFormula = lookupStoredFormula();
            const std::string storedError = isGlobal
                ? m_graph->getGlobalParamExprError(pdef.id)
                : m_graph->getNodeParamExprError(nodeId, pdef.id);

            MathScalarWidgetConfig scfg;
            scfg.label = "##val";
            scfg.widget = widget;
            scfg.is_int = true;
            scfg.width = itemWidth;
            scfg.current_value = static_cast<double>(val64);
            scfg.has_stored_formula = storedFormula.has_value();
            scfg.stored_formula = storedFormula.value_or("");
            scfg.stored_error = storedError;
            scfg.has_min = ui.has_min;
            scfg.has_max = ui.has_max;
            scfg.min_val = static_cast<double>(min64);
            scfg.max_val = static_cast<double>(max64);
            scfg.step = static_cast<double>(step64);
            scfg.drag_speed = 0.25f;
            scfg.display_format = fmt;
            scfg.unit_suffix = pdef.unit;
            scfg.display_precision = m_graph->getDisplayPrecision();
            scfg.base_tooltip = pdef.tooltip;
            scfg.in_node_body = inNodeBody;

            handleMathScalarResult(drawMathScalarWidget(m_paramMathSession, scfg));
            break;
        }

        case gamedata::ParameterType::Bool: {
            bool bVal = currentVal.isBool() ? currentVal.asBool() : false;
            const std::string& cbLabel = inNodeBody ? baseLabel : fullLabel;
            if (ImGui::Checkbox(cbLabel.c_str(), &bVal)) {
                commitDiscrete(gamedata::ParamValue::boolean(bVal));
            }
            handleHoverParamTooltip(pdef, hoveredTooltipOut, inNodeBody);
            break;
        }

        case gamedata::ParameterType::Enum:
        case gamedata::ParameterType::ResourceChoice: {
            ImGui::TextUnformatted(inNodeBody ? baseLabel.c_str() : fullLabel.c_str());
            handleHoverParamTooltip(pdef, hoveredTooltipOut, inNodeBody);

            std::optional<std::string> curKey = currentVal.isString()
                ? std::optional<std::string>(currentVal.asString())
                : std::nullopt;
            std::string preview;
            if (!curKey.has_value()) {
                preview = "(None)";
            } else if (pdef.type == gamedata::ParameterType::Enum) {
                preview = getOptionDisplayLabel(gameData.findOptionSet(pdef.option_set), *curKey);
            } else {
                preview = getResourceDisplayName(gameData, *curKey);
            }
            if (preview.empty()) {
                preview = "(None available)";
            }

            ImTextureID selectedTex = 0;
            if (pdef.type == gamedata::ParameterType::Enum && curKey.has_value()) {
                selectedTex = IconCache::instance().getOptionIconIfReady(
                    m_iconPackageId, pdef.option_set, *curKey);
            }
            const float frameH = ImGui::GetFrameHeight();
            const float spacing = ImGui::GetStyle().ItemSpacing.x;

            const gamedata::OptionSet* enumOptionSet = (pdef.type == gamedata::ParameterType::Enum)
                ? gameData.findOptionSet(pdef.option_set)
                : nullptr;
            auto handleEnumComboHover = [&]() {
                if (ImGui::IsItemHovered()) {
                    handleHoverTooltipText(
                        buildEnumComboTooltipText(pdef, enumOptionSet, curKey),
                        hoveredTooltipOut, inNodeBody);
                }
            };

            if (inNodeBody && !isGlobal) {
                float btnWidth = (itemWidth > 0.0f ? itemWidth : 120.0f);
                if (selectedTex != 0) {
                    ImGui::Image(selectedTex, ImVec2(frameH, frameH));
                    handleEnumComboHover();
                    ImGui::SameLine();
                    btnWidth = std::max(40.0f, btnWidth - (frameH + spacing));
                }
                std::string btnText = preview + "##choice";
                if (ImGui::Button(btnText.c_str(), ImVec2(btnWidth, 0.0f))) {
                    ImVec2 bl(ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().y);
                    m_pendingBodyParamPopup = PendingParamPopup{
                        true, nodeId, pdef.id, -1, ed::CanvasToScreen(bl)};
                }
                handleEnumComboHover();
            } else {
                float comboWidth = itemWidth;
                if (selectedTex != 0) {
                    ImGui::Image(selectedTex, ImVec2(frameH, frameH));
                    handleEnumComboHover();
                    ImGui::SameLine();
                    if (comboWidth > 0.0f) {
                        comboWidth = std::max(40.0f, comboWidth - (frameH + spacing));
                    }
                }
                ImGui::SetNextItemWidth(comboWidth);
                if (ImGui::BeginCombo("##val", preview.c_str())) {
                    renderChoiceListItems(
                        gameData, m_iconPackageId, pdef, ui, currentVal, false,
                        [&](const gamedata::ParamValue& chosen) {
                            commitDiscrete(chosen);
                        });
                    ImGui::EndCombo();
                }
                handleEnumComboHover();
            }
            break;
        }

        case gamedata::ParameterType::Slots: {
            ImGui::TextUnformatted(inNodeBody ? baseLabel.c_str() : fullLabel.c_str());
            handleHoverParamTooltip(pdef, hoveredTooltipOut, inNodeBody);

            const size_t slotCount = ui.slot_count;
            if (slotCount == 0) {
                ImGui::TextDisabled("(0 slots)");
                break;
            }

            gamedata::ParamValue::SlotsArray curSlots;
            if (currentVal.isSlots()) {
                curSlots = currentVal.asSlots();
            }
            curSlots.resize(slotCount, std::nullopt);

            const gamedata::OptionSet* os = gameData.findOptionSet(pdef.option_set);
            const ImGuiStyle& style = ImGui::GetStyle();
            const float availW = (itemWidth > 0.0f) ? itemWidth : ImGui::GetContentRegionAvail().x;
            const float frameH = ImGui::GetFrameHeight();
            float lineUsedW = 0.0f;

            for (size_t i = 0; i < slotCount; ++i) {
                ImGui::PushID(static_cast<int>(i));
                const bool hasSlotKey = curSlots[i].has_value() && !curSlots[i]->empty();
                std::string slotLabel = hasSlotKey
                    ? getOptionDisplayLabel(os, *curSlots[i])
                    : "Empty";
                ImTextureID slotTex = hasSlotKey
                    ? IconCache::instance().getOptionIconIfReady(
                          m_iconPackageId, pdef.option_set, *curSlots[i])
                    : 0;
                std::string btnDisp = "[" + slotLabel + "]";
                float btnW = ImGui::CalcTextSize(btnDisp.c_str()).x + style.FramePadding.x * 2.0f;
                float itemW = btnW + (slotTex != 0 ? (frameH + style.ItemSpacing.x) : 0.0f);

                if (i > 0 && lineUsedW + style.ItemSpacing.x + itemW <= availW) {
                    ImGui::SameLine();
                    lineUsedW += style.ItemSpacing.x + itemW;
                } else {
                    lineUsedW = itemW;
                }

                auto handleSlotChipHover = [&]() {
                    if (ImGui::IsItemHovered()) {
                        handleHoverTooltipText(
                            buildSlotChipTooltipText(pdef, os, curSlots[i]),
                            hoveredTooltipOut, inNodeBody);
                    }
                };

                if (slotTex != 0) {
                    ImGui::Image(slotTex, ImVec2(frameH, frameH));
                    handleSlotChipHover();
                    ImGui::SameLine();
                }

                std::string btnId = btnDisp + "##slot";
                if (ImGui::Button(btnId.c_str())) {
                    if (inNodeBody && !isGlobal) {
                        ImVec2 bl(ImGui::GetItemRectMin().x, ImGui::GetItemRectMax().y);
                        m_pendingBodyParamPopup = PendingParamPopup{
                            true, nodeId, pdef.id, static_cast<int>(i), ed::CanvasToScreen(bl)};
                    } else {
                        ImGui::OpenPopup("##slot_picker");
                    }
                }
                handleSlotChipHover();

                if (!inNodeBody && ImGui::IsPopupOpen("##slot_picker")) {
                    ImGui::SetNextWindowSizeConstraints(ImVec2(180.0f, 0.0f), ImVec2(420.0f, 360.0f));
                }
                if (!inNodeBody && ImGui::BeginPopup("##slot_picker")) {
                    renderSlotListItems(
                        gameData, m_iconPackageId, pdef, ui, curSlots, i,
                        [&](const gamedata::ParamValue& chosenSlots) {
                            commitDiscrete(chosenSlots);
                        });
                    ImGui::EndPopup();
                }
                ImGui::PopID();
            }
            break;
        }
    }

    ImGui::PopID();
}

void FactoryNodeEditor::drawDeferredBodyParamPopup() {
    ed::Suspend();
    if (ImGui::IsPopupOpen("##body_param_popup")) {
        ImGui::SetNextWindowSizeConstraints(ImVec2(180.0f, 0.0f), ImVec2(420.0f, 360.0f));
    }
    if (ImGui::BeginPopup("##body_param_popup")) {
        const auto& gameData = m_graph->getGameData();
        const Node* node = m_graph->getNode(m_activeBodyParamPopup.nodeId);
        const gamedata::ParameterDef* pdef = gameData.findParameter(m_activeBodyParamPopup.paramId);
        if (!node || !pdef) {
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            ed::Resume();
            return;
        }
        const gamedata::NodeEval* eval = m_graph->getNodeEval(node->id);
        gamedata::EvaluatedParamUi ui = resolveEffectiveParamUi(gameData, eval, *pdef);
        if (!ui.visible) {
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            ed::Resume();
            return;
        }

        gamedata::ParamValue currentVal = resolveEffectiveParamValue(*node, eval, *pdef);
        if (pdef->type == gamedata::ParameterType::Slots && m_activeBodyParamPopup.slotIndex >= 0) {
            size_t slotIdx = static_cast<size_t>(m_activeBodyParamPopup.slotIndex);
            gamedata::ParamValue::SlotsArray curSlots;
            if (currentVal.isSlots()) {
                curSlots = currentVal.asSlots();
            }
            curSlots.resize(ui.slot_count, std::nullopt);
            if (slotIdx < ui.slot_count) {
                renderSlotListItems(
                    gameData, m_iconPackageId, *pdef, ui, curSlots, slotIdx,
                    [&](const gamedata::ParamValue& chosenSlots) {
                        executeParamChangeCommand(node->id, pdef->id, chosenSlots);
                    });
            } else {
                ImGui::CloseCurrentPopup();
            }
        } else if (pdef->type == gamedata::ParameterType::Enum ||
                   pdef->type == gamedata::ParameterType::ResourceChoice) {
            renderChoiceListItems(
                gameData, m_iconPackageId, *pdef, ui, currentVal, true,
                [&](const gamedata::ParamValue& chosen) {
                    executeParamChangeCommand(node->id, pdef->id, chosen);
                });
        }
        ImGui::EndPopup();
    }
    ed::Resume();
}

std::string FactoryNodeEditor::formatMetricValue(
    const gamedata::MetricDef& mdef,
    double canonicalVal,
    const FactoryGraph& graph) {
    const double dispVal = mdef.is_rate ? graph.toDisplayRate(canonicalVal) : canonicalVal;
    const numfmt::DisplayPrecision precision = graph.getDisplayPrecision();
    const std::string rateSuffix = mdef.is_rate ? gamedata::rateUnitSuffix(graph.getRateUnit()) : std::string{};

    if (const auto siSpec = numfmt::parseSiUnit(mdef.unit); siSpec.has_value()) {
        const auto scaled = numfmt::formatSiScaled(dispVal, *siSpec, precision);
        return scaled.number + " " + scaled.unit + rateSuffix;
    }

    std::string out;
    if (!mdef.format.empty() && numfmt::isIntegerFormatSpec(mdef.format)) {
        const double safeVal = (std::abs(dispVal) < numfmt::kDisplayZeroEpsilon) ? 0.0 : dispVal;
        out = formatDoubleScalar(mdef.format, safeVal);
        numfmt::detail::normalizeNegativeZero(out);
    } else if (numfmt::isPlainNumericFormatSpec(mdef.format)) {
        out = numfmt::formatNumber(dispVal, precision);
    } else {
        out = formatDoubleScalar(mdef.format, dispVal);
    }

    const std::string unitStr = mdef.unit + rateSuffix;
    if (!unitStr.empty()) {
        if (unitStr != "%" && unitStr.front() != '/') {
            out += ' ';
        }
        out += unitStr;
    }
    return out;
}

std::string FactoryNodeEditor::formatNodeMachineCountText(const Node& node) const {
    std::string countStr = numfmt::formatNumber(node.machine_count, m_graph->getDisplayPrecision());
    if (!node.machine_constraint_error.empty()) {
        return countStr + " [!]";
    }
    if (node.machine_constraint >= 0.0) {
        const ConstraintMode resolved = m_solver->getResolvedNodeConstraintMode(node.id);
        const char tag = (resolved == ConstraintMode::LIMIT) ? 'L'
                       : (resolved == ConstraintMode::PUSH)  ? 'P' : 'T';
        if (m_solver->isNodeGoalBottlenecked(node.id)) {
            return countStr + " [!" + tag + "]";
        }
        return countStr + " [" + tag + "]";
    }
    return countStr;
}

std::string FactoryNodeEditor::formatPinRateText(const Port& port) const {
    const double displayRate = m_graph->toResourceDisplayRate(port.resource_key, port.rate);
    const numfmt::DisplayPrecision precision = m_graph->getDisplayPrecision();
    std::string rateStr;
    if (const auto siSpec = resourceSiUnitSpec(m_graph->getGameData(), port.resource_key); siSpec.has_value()) {
        rateStr = numfmt::formatSiScaled(displayRate, *siSpec, precision).combined();
    } else {
        rateStr = numfmt::formatNumber(displayRate, precision);
    }

    if (!port.constraint_expr_error.empty()) {
        return rateStr + " [!]";
    }
    const bool hasNumericConstraint = port.user_constraint >= 0.0;
    const bool hasUnratedPush = (port.user_constraint < 0.0 && port.constraint_mode == ConstraintMode::PUSH);
    if (hasNumericConstraint) {
        const ConstraintMode resolved = m_solver->getResolvedConstraintMode(port.id);
        const char tag = (resolved == ConstraintMode::LIMIT) ? 'L'
                       : (resolved == ConstraintMode::PUSH)  ? 'P' : 'T';
        if (m_solver->isGoalBottlenecked(port.id)) {
            return rateStr + " [!" + tag + "]";
        }
        return rateStr + " [" + tag + "]";
    }
    if (hasUnratedPush) {
        return rateStr + " [P]";
    }
    return rateStr;
}

std::string FactoryNodeEditor::formatLinkRateText(const Connection& connection) const {
    return "Current Rate: " + formatResourceValueWithUnit(*m_graph, connection.resource_key, connection.rate);
}

std::string FactoryNodeEditor::formatLinkPillText(const Connection& connection) const {
    if (connection.state == WireState::INVALID) {
        return "Mismatch";
    }
    return formatResourceValueWithUnit(*m_graph, connection.resource_key, connection.rate);
}

std::string FactoryNodeEditor::buildLinkTooltipText(
    const Connection& connection, bool hoveringWaypoint, bool hoveringLinkLabel) const {
    const auto& gameData = m_graph->getGameData();
    const Resource* res = gameData.findResource(connection.resource_key);
    std::string tip = res ? res->name : connection.resource_key;
    if (tip.empty()) {
        tip = "Connection";
    }
    tip += "\nFlow: " + formatResourceValueWithUnit(*m_graph, connection.resource_key, connection.rate);
    if (connection.state == WireState::INVALID) {
        tip += "\nStatus: Invalid (resource mismatch)";
    } else if (connection.state == WireState::INACTIVE) {
        tip += "\nStatus: Inactive (endpoint muted or blocked)";
    }
    if (hoveringWaypoint) {
        tip += "\nWaypoint: Drag to move · Double-click or Delete to remove";
    } else if (hoveringLinkLabel) {
        tip += "\nDrag label to route wire";
    }
    return tip;
}

std::string FactoryNodeEditor::buildPinTooltipText(
    const Port& port, const Resource& res, bool hasExcess) const {
    const std::string& resKey = !port.resource_key.empty() ? port.resource_key : res.id;
    std::string tip = res.name;
    if (hasExcess) {
        tip += "\nExcess: " + formatResourceValueWithUnit(*m_graph, resKey, port.excess_rate);
    }
    if (!port.constraint_expr_error.empty()) {
        tip += "\nINVALID FORMULA: " + port.constraint_expr_error;
        if (!port.constraint_expr.empty()) {
            tip += " (" + port.constraint_expr + ")";
        }
    }
    const bool hasNumericConstraint = port.user_constraint >= 0.0;
    const bool hasUnratedPush = (port.user_constraint < 0.0 && port.constraint_mode == ConstraintMode::PUSH);
    if (hasNumericConstraint || hasUnratedPush || port.constraint_mode != ConstraintMode::AUTO) {
        const ConstraintMode resolved = m_solver->getResolvedConstraintMode(port.id);
        const char* modeLabel = constraintModeToString(resolved);
        if (hasNumericConstraint) {
            const std::string valStr = formatResourceValueWithUnit(*m_graph, resKey, port.user_constraint);
            const double sat = m_solver->getGoalSaturation(port.id);
            if (sat >= 0.0) {
                const bool bottlenecked = m_solver->isGoalBottlenecked(port.id);
                char satBuf[64];
                snprintf(satBuf, sizeof(satBuf), " (%.1f%%%s)",
                         sat * 100.0, bottlenecked ? " - Bottlenecked" : "");
                tip += "\n" + std::string(modeLabel) + ": " + valStr + satBuf;
            } else {
                tip += "\n" + std::string(modeLabel) + ": " + valStr;
            }
        } else if (hasUnratedPush) {
            tip += "\nMode: PUSH (Unrated - No Overflow)";
        } else {
            tip += "\nMode: " + std::string(modeLabel);
        }
    }
    if (port.constraint_expr_error.empty() && expr::isMathFormula(port.constraint_expr)) {
        tip += "\nFormula: = " + port.constraint_expr;
    }
    return tip;
}

std::string FactoryNodeEditor::buildNodeTooltipText(
    const Node& node,
    const gamedata::NodeEval* nodeEval,
    const gamedata::NodeMetricsResult* nodeMetrics) const {
    const auto& gameData = m_graph->getGameData();
    const Machine* mach = gameData.findMachine(node.machine_key);
    const Recipe* rec = gameData.findRecipe(node.selected_recipe_key);

    std::string tip = node.name;
    if (mach) {
        tip += "\nMachine: " + mach->name;
    } else if (!node.machine_key.empty()) {
        tip += "\nMachine: " + node.machine_key;
    }
    tip += "\nMachines: " + numfmt::formatNumber(node.machine_count, m_graph->getDisplayPrecision());
    if (node.muted) {
        tip += "\nStatus: MUTED";
    }
    if (!node.machine_constraint_error.empty()) {
        tip += "\nINVALID FORMULA (Machines): " + node.machine_constraint_error;
        if (!node.machine_constraint_expr.empty()) {
            tip += " (" + node.machine_constraint_expr + ")";
        }
    } else if (node.machine_constraint >= 0.0) {
        const ConstraintMode resolved = m_solver->getResolvedNodeConstraintMode(node.id);
        const char* modeLabel = constraintModeToString(resolved);
        const std::string valStr = numfmt::formatNumber(node.machine_constraint, m_graph->getDisplayPrecision());
        const double sat = m_solver->getNodeGoalSaturation(node.id);
        if (sat >= 0.0) {
            const bool bottlenecked = m_solver->isNodeGoalBottlenecked(node.id);
            char satBuf[64];
            snprintf(satBuf, sizeof(satBuf), " (%.1f%%%s)",
                     sat * 100.0, bottlenecked ? " - Bottlenecked" : "");
            tip += "\nMachine " + std::string(modeLabel) + ": " + valStr + satBuf;
        } else {
            tip += "\nMachine " + std::string(modeLabel) + ": " + valStr;
        }
        if (expr::isMathFormula(node.machine_constraint_expr)) {
            tip += "\nMachine Formula: = " + node.machine_constraint_expr;
        }
    }

    gamedata::EvalStatus evalStatus = nodeEval ? nodeEval->status : gamedata::EvalStatus::OK;
    if (node.is_unresolved) {
        evalStatus = gamedata::EvalStatus::ERROR;
    }
    if (evalStatus != gamedata::EvalStatus::OK) {
        tip += "\nStatus: ";
        tip += node.is_unresolved ? "UNRESOLVED" : evalStatusLabel(evalStatus);
    }
    if (node.is_unresolved) {
        if (!node.selected_recipe_key.empty()) {
            tip += "\nMissing/unresolved recipe: " + node.selected_recipe_key;
        }
        if (!node.machine_key.empty() && !mach) {
            tip += "\nMissing/unresolved machine: " + node.machine_key;
        }
    }

    if (nodeEval) {
        for (const auto& msg : nodeEval->messages) {
            tip += "\n[";
            tip += evalStatusLabel(msg.severity);
            tip += "] ";
            tip += msg.text;
        }
    }
    if (nodeMetrics) {
        for (const auto& msg : nodeMetrics->messages) {
            tip += "\n[";
            tip += evalStatusLabel(msg.severity);
            tip += "] ";
            tip += msg.text;
        }
    }

    if (rec && !rec->setup.empty()) {
        tip += "\nSetup:";
        for (const auto& item : rec->setup) {
            tip += "\n  " + getResourceDisplayName(gameData, item.resource) +
                   " x" + formatDoubleScalar("%.4g", item.amount);
        }
    }

    if (nodeMetrics && evalStatus != gamedata::EvalStatus::BLOCKED && evalStatus != gamedata::EvalStatus::ERROR) {
        bool headerAdded = false;
        for (const auto& mdef : gameData.metrics) {
            if (!metricHasDisplayLocation(mdef, gamedata::MetricDisplayLocation::Tooltip)) continue;
            const auto* nm = nodeMetrics->findMetric(mdef.id);
            if (!nm || !nm->enabled) continue;
            if (!headerAdded) {
                tip += "\nMetrics:";
                headerAdded = true;
            }
            std::string mLabel = mdef.label.empty() ? mdef.id : mdef.label;
            tip += "\n  " + mLabel + ": ";
            if (nm->status == gamedata::EvalStatus::ERROR) {
                tip += "Error";
                if (!nm->error_message.empty()) {
                    tip += " (" + nm->error_message + ")";
                }
            } else {
                tip += formatMetricValueString(mdef, nm->value, *m_graph);
            }
        }
    }

    return tip;
}

std::string FactoryNodeEditor::formatSplitSignRowLabel(
    std::string_view customLabel,
    std::string_view defaultLabel,
    std::string_view signTag) {
    const std::string_view base = customLabel.empty() ? defaultLabel : customLabel;
    std::string out;
    out.reserve(base.size() + signTag.size() + 3);
    out.append(base);
    out.append(" (");
    out.append(signTag);
    out.push_back(')');
    return out;
}

std::string FactoryNodeEditor::buildEnumComboTooltipText(
    const gamedata::ParameterDef& pdef,
    const gamedata::OptionSet* optionSet,
    const std::optional<std::string>& selectedKey) {
    std::string tip = pdef.tooltip;
    if (optionSet && selectedKey.has_value() && !selectedKey->empty()) {
        if (const auto* optDef = optionSet->findOption(*selectedKey); optDef && !optDef->tooltip.empty()) {
            const std::string disp = optDef->label.empty() ? optDef->key : optDef->label;
            if (!tip.empty()) {
                tip += "\n\n";
            }
            tip += disp;
            tip += '\n';
            tip += optDef->tooltip;
        }
    }
    return tip;
}

std::string FactoryNodeEditor::buildSlotChipTooltipText(
    const gamedata::ParameterDef& pdef,
    const gamedata::OptionSet* optionSet,
    const std::optional<std::string>& slotKey) {
    if (optionSet && slotKey.has_value() && !slotKey->empty()) {
        if (const auto* optDef = optionSet->findOption(*slotKey); optDef && !optDef->tooltip.empty()) {
            const std::string disp = optDef->label.empty() ? optDef->key : optDef->label;
            return disp + "\n" + optDef->tooltip;
        }
    }
    return pdef.tooltip;
}

void FactoryNodeEditor::drawMachineSelectorRow(const Node& node, float comboWidth, const char* starButtonId) {
    const auto& gameData = m_graph->getGameData();
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const float fontSize = ImGui::GetFontSize();

    std::vector<std::string> allowedMachines;
    if (const Recipe* nodeRec = gameData.findRecipe(node.selected_recipe_key)) {
        allowedMachines.reserve(nodeRec->compatible_machine_ids.size());
        for (const auto& mKey : nodeRec->compatible_machine_ids) {
            if (m_graph->isMachineVisibleForRecipe(mKey, node.selected_recipe_key)) {
                allowedMachines.push_back(mKey);
            }
        }
    }

    const bool isCurrentMachineValid =
        std::find(allowedMachines.begin(), allowedMachines.end(), node.machine_key) != allowedMachines.end();

    if (allowedMachines.size() > 1 || (!allowedMachines.empty() && !isCurrentMachineValid)) {
        std::string currentMachineName = node.machine_key;
        if (const Machine* currentMach = gameData.findMachine(node.machine_key)) {
            currentMachineName = currentMach->name;
        } else if (node.machine_key.empty()) {
            currentMachineName = "None";
        }

        const float starBtnSize = ImGui::GetFrameHeight();
        const float itemSpacing = ImGui::GetStyle().ItemSpacing.x;
        const float effectiveWidth = (comboWidth > 0.0f)
            ? comboWidth
            : std::max(80.0f, ImGui::GetContentRegionAvail().x - starBtnSize - itemSpacing);

        ImGui::SetNextItemWidth(effectiveWidth);
        if (ImGui::BeginCombo("##machine_selector", currentMachineName.c_str())) {
            std::vector<const Machine*> validMachines;
            validMachines.reserve(allowedMachines.size());
            int selectedIdx = -1;
            for (const auto& mKey : allowedMachines) {
                const Machine* machPtr = gameData.findMachine(mKey);
                if (!machPtr) continue;
                if (node.machine_key == mKey) {
                    selectedIdx = static_cast<int>(validMachines.size());
                }
                validMachines.push_back(machPtr);
            }

            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(validMachines.size()));
            if (selectedIdx >= 0) {
                clipper.IncludeItemByIndex(selectedIdx);
            }
            while (clipper.Step()) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    const Machine& machine = *validMachines[static_cast<size_t>(i)];
                    const bool isSelected = (node.machine_key == machine.id);

                    ImGui::PushID(machine.id.c_str());
                    ImGui::Image(
                        IconCache::instance().getMachineIcon(m_iconPackageId, machine),
                        ImVec2(fontSize, fontSize));
                    ImGui::SameLine();

                    if (ImGui::Selectable(machine.name.c_str(), isSelected)) {
                        if (node.machine_key != machine.id) {
                            executeCommand(std::make_unique<ChangeMachineCommand>(
                                node.id, node.machine_key, machine.id));
                        }
                    }

                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Speed: %.2fx", machine.speed);
                    }
                    if (isSelected) ImGui::SetItemDefaultFocus();
                    ImGui::PopID();
                }
            }
            ImGui::EndCombo();
        }

        ImGui::SameLine();
        const bool isPref = m_graph->isMachinePreferred(node.machine_key);
        if (ui_icons::starToggleButton(
                starButtonId,
                isPref,
                starBtnSize,
                ImGui::GetColorU32(pal.starPreferred),
                ImGui::GetColorU32(pal.textMuted))) {
            m_graph->setMachinePreferred(node.machine_key, !isPref);
            m_isDirty = true;
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(isPref ? "Unmark as Preferred Default" : "Set as Preferred Default for new nodes");
        }
    } else {
        const Machine* machPtr = gameData.findMachine(node.machine_key);
        if (machPtr) {
            const std::string variantId = resolveNodeMachineVariantIconId(*m_graph, node);
            ImTextureID icon = variantId.empty()
                ? IconCache::instance().getMachineIcon(m_iconPackageId, *machPtr)
                : IconCache::instance().getMachineIcon(m_iconPackageId, *machPtr, variantId);
            ImGui::Image(icon, ImVec2(fontSize, fontSize));
            ImGui::SameLine();
            ImGui::TextUnformatted(machPtr->name.c_str());
        } else if (!node.machine_key.empty()) {
            ImGui::TextDisabled("%s", node.machine_key.c_str());
        } else {
            ImGui::TextDisabled("None");
        }
    }
}

namespace {

bool parseHexColorRgb(std::string_view hex, ImVec4& out) {
    if (hex.size() != 7 || hex[0] != '#') {
        return false;
    }
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    int vals[6];
    for (size_t i = 0; i < 6; ++i) {
        vals[i] = nibble(hex[i + 1]);
        if (vals[i] < 0) return false;
    }
    out = ImVec4(
        static_cast<float>((vals[0] << 4) | vals[1]) / 255.0f,
        static_cast<float>((vals[2] << 4) | vals[3]) / 255.0f,
        static_cast<float>((vals[4] << 4) | vals[5]) / 255.0f,
        1.0f);
    return true;
}

std::string formatResourceDisplayRateWithUnit(
    const FactoryGraph& graph,
    std::string_view resourceKey,
    double ratePerSec) {
    const double disp = graph.toResourceDisplayRate(resourceKey, ratePerSec);
    const numfmt::DisplayPrecision prec = graph.getDisplayPrecision();
    if (const auto siSpec = graph.resourceSiUnitSpec(resourceKey); siSpec.has_value()) {
        return numfmt::formatSiScaled(disp, *siSpec, prec).combined();
    }
    return numfmt::formatNumber(disp, prec) + graph.formatResourceRateSpacedSuffix(resourceKey);
}

} // namespace

void FactoryNodeEditor::drawMetricsSummaryBlock(
    const std::vector<gamedata::MetricTotal>& metrics,
    const char* tableId) {
    const auto& gameData = m_graph->getGameData();

    if (metrics.empty()) {
        ImGui::TextDisabled("No totals metrics.");
        return;
    }

    bool anyShown = false;
    if (ImGui::BeginTable(tableId, 2,
                          ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
        ImGui::TableSetupColumn("Metric", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthFixed);

        auto drawRightAlignedMath = [](const std::string& text, bool muted) {
            ScopedFont mf(FontRegistry::resolveMathFont());
            const float availW = ImGui::GetContentRegionAvail().x;
            const float textW = ImGui::CalcTextSize(text.c_str()).x;
            if (textW < availW) {
                ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (availW - textW));
            }
            if (muted) {
                ImGui::TextDisabled("%s", text.c_str());
            } else {
                ImGui::TextUnformatted(text.c_str());
            }
        };

        auto emitTooltip = [](const gamedata::MetricTotal& tot) {
            if (ImGui::IsItemHovered()) {
                const char* aggStr = "Sum";
                if (tot.aggregate == gamedata::MetricAggregate::Max) aggStr = "Max";
                else if (tot.aggregate == gamedata::MetricAggregate::Min) aggStr = "Min";
                ImGui::SetTooltip("Aggregate: %s (%zu active nodes)", aggStr, tot.contributing_nodes);
            }
        };

        for (const auto& tot : metrics) {
            const gamedata::MetricDef* mdef = gameData.findMetric(tot.metric_id);
            if (!mdef) {
                continue;
            }
            anyShown = true;
            std::string mLabel = mdef->label.empty() ? mdef->id : mdef->label;
            ImGui::PushID(mdef->id.c_str());

            if (!tot.has_value) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(mLabel.c_str());
                emitTooltip(tot);
                ImGui::TableNextColumn();
                drawRightAlignedMath("-", true);
            } else if (tot.split_sign) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(mLabel.c_str());
                emitTooltip(tot);
                ImGui::TableNextColumn();
                drawRightAlignedMath(formatMetricValueString(*mdef, tot.net_sum, *m_graph), false);

                const std::string posLabel = formatSplitSignRowLabel(mdef->positive_label, "Consumed", "+");
                const std::string negLabel = formatSplitSignRowLabel(mdef->negative_label, "Generated", "-");

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Indent(12.0f);
                ImGui::TextDisabled("%s", posLabel.c_str());
                ImGui::Unindent(12.0f);
                ImGui::TableNextColumn();
                drawRightAlignedMath(formatMetricValueString(*mdef, tot.positive_sum, *m_graph), true);

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Indent(12.0f);
                ImGui::TextDisabled("%s", negLabel.c_str());
                ImGui::Unindent(12.0f);
                ImGui::TableNextColumn();
                drawRightAlignedMath(formatMetricValueString(*mdef, tot.negative_sum, *m_graph), true);
            } else {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(mLabel.c_str());
                emitTooltip(tot);
                ImGui::TableNextColumn();
                drawRightAlignedMath(formatMetricValueString(*mdef, tot.value, *m_graph), false);
            }
            ImGui::PopID();
        }
        ImGui::EndTable();
    }

    if (!anyShown) {
        ImGui::TextDisabled("No totals metrics.");
    }
}

void FactoryNodeEditor::drawResourceBalanceBlock(
    const gamedata::PanelSectionDef& secDef,
    const ResourceBalanceResult& balance,
    int panelSlot,
    size_t sectionIdx) {
    const auto& gameData = m_graph->getGameData();
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const float fontSize = ImGui::GetFontSize();
    const float rowH = std::max(22.0f, fontSize + 6.0f);
    const float iconSize = std::max(14.0f, fontSize * 0.95f);

    const bool hasAny =
        (secDef.show_inputs && !balance.inputs.empty()) ||
        (secDef.show_outputs && !balance.outputs.empty()) ||
        (secDef.show_excess && !balance.excess.empty());
    if (!hasAny) {
        ImGui::TextDisabled("No boundary resource flows in current scope.");
        return;
    }

    ImFont* mathFont = FontRegistry::resolveMathFont();
    ImFont* uiFont = ImGui::GetFont();

    auto drawSubgroup = [&](const char* groupTag,
                            const char* heading,
                            const ImVec4& accentColor,
                            bool tintValueAmber,
                            const std::vector<ResourceBalanceRow>& rows) {
        if (rows.empty()) {
            return;
        }
        ImGui::PushID(groupTag);
        ImGui::PushStyleColor(ImGuiCol_Text, accentColor);
        ImGui::Text("%s (%zu)", heading, rows.size());
        ImGui::PopStyleColor();

        for (size_t ri = 0; ri < rows.size(); ++ri) {
            const ResourceBalanceRow& row = rows[ri];
            ImGui::PushID(static_cast<int>(ri));

            const ImVec2 rowMin = ImGui::GetCursorScreenPos();
            const float availW = std::max(60.0f, ImGui::GetContentRegionAvail().x);

            const bool clicked = ImGui::Selectable(
                "##rb_row", false, ImGuiSelectableFlags_AllowDoubleClick, ImVec2(availW, rowH));
            const bool doubleClicked = clicked && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
            if (clicked && !row.contributing_node_ids.empty()) {
                if (doubleClicked) {
                    selectNodes(row.contributing_node_ids, /*append=*/false);
                    if (row.contributing_node_ids.size() == 1) {
                        focusNode(row.contributing_node_ids.front(), /*zoomToFit=*/true);
                    } else {
                        fitSelection();
                    }
                } else {
                    selectNodes(row.contributing_node_ids, ImGui::GetIO().KeyShift);
                }
            }

            const std::string rateText = formatResourceDisplayRateWithUnit(
                *m_graph, row.resource_key, row.rate_per_s);

            if (ImGui::IsItemHovered()) {
                ImGui::BeginTooltip();
                ImGui::TextUnformatted(row.display_name.c_str());
                {
                    ScopedFont mf(mathFont);
                    ImGui::TextColored(tintValueAmber ? pal.statusWarning : pal.textPrimary,
                                       "%s", rateText.c_str());
                }
                if (!row.contributing_node_ids.empty()) {
                    ImGui::Separator();
                    ImGui::TextDisabled("Contributing nodes (%zu):", row.contributing_node_ids.size());
                    const size_t limit = std::min<size_t>(row.contributing_node_ids.size(), 10);
                    for (size_t ni = 0; ni < limit; ++ni) {
                        if (const Node* n = m_graph->getNode(row.contributing_node_ids[ni])) {
                            const char* nName = !n->name.empty() ? n->name.c_str() : n->selected_recipe_key.c_str();
                            ImGui::BulletText("%s", nName);
                        }
                    }
                    if (row.contributing_node_ids.size() > limit) {
                        ImGui::TextDisabled("...and %zu more", row.contributing_node_ids.size() - limit);
                    }
                }
                ImGui::Separator();
                ImGui::TextDisabled("Click to select · Shift+Click to add · Double-click to fit");
                ImGui::EndTooltip();
            }

            ImDrawList* dl = ImGui::GetWindowDrawList();
            const float padX = 4.0f;
            float xLeft = rowMin.x + padX;
            const float midY = rowMin.y + rowH * 0.5f;

            if (const Resource* res = gameData.findResource(row.resource_key)) {
                ImTextureID icon = IconCache::instance().getResourceIcon(m_iconPackageId, *res);
                const float iconY = rowMin.y + (rowH - iconSize) * 0.5f;
                dl->AddImage(icon, ImVec2(xLeft, iconY), ImVec2(xLeft + iconSize, iconY + iconSize));
                xLeft += iconSize + 6.0f;
            }

            const ImVec2 rateSize = mathFont
                ? mathFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, rateText.c_str())
                : ImGui::CalcTextSize(rateText.c_str());
            const float rateX = std::max(xLeft + 24.0f, rowMin.x + availW - padX - rateSize.x);
            const ImU32 rateCol = ImGui::GetColorU32(tintValueAmber ? pal.statusWarning : pal.textPrimary);
            dl->AddText(mathFont, fontSize, ImVec2(rateX, midY - rateSize.y * 0.5f), rateCol, rateText.c_str());

            const float nameClipMaxX = std::max(xLeft, rateX - 6.0f);
            const ImVec4 clipRect(xLeft, rowMin.y, nameClipMaxX, rowMin.y + rowH);
            const ImVec2 nameSize = uiFont
                ? uiFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, row.display_name.c_str())
                : ImGui::CalcTextSize(row.display_name.c_str());
            dl->AddText(uiFont, fontSize, ImVec2(xLeft, midY - nameSize.y * 0.5f),
                        ImGui::GetColorU32(pal.textPrimary),
                        row.display_name.c_str(), nullptr, 0.0f, &clipRect);

            ImGui::PopID();
        }
        ImGui::Spacing();
        ImGui::PopID();
    };

    ImGui::PushID(panelSlot * 1024 + static_cast<int>(sectionIdx));
    if (secDef.show_inputs) {
        drawSubgroup("in", "Inputs (Imports)", pal.statusInfo, false, balance.inputs);
    }
    if (secDef.show_outputs) {
        drawSubgroup("out", "Outputs (Exports)", pal.statusOk, false, balance.outputs);
    }
    if (secDef.show_excess) {
        drawSubgroup("exc", "Excess (Byproducts)", pal.statusWarning, true, balance.excess);
    }
    ImGui::PopID();
}

void FactoryNodeEditor::drawGroupBreakdownBlock(
    const gamedata::PanelSectionDef& secDef,
    const std::vector<GroupBreakdownRow>& groups,
    int panelSlot,
    size_t sectionIdx) {
    const auto& gameData = m_graph->getGameData();
    const theme::ThemePalette& pal = theme::getActiveThemePalette();

    if (groups.empty()) {
        ImGui::TextDisabled("No matching machines in current scope.");
        return;
    }

    const float fontSize = ImGui::GetFontSize();
    const float badgeFontSize = std::max(10.0f, fontSize * 0.80f);
    const float rowH = std::max(24.0f, fontSize + 8.0f);
    const float iconSize = std::max(16.0f, fontSize * 1.05f);
    ImFont* mathFont = FontRegistry::resolveMathFont();
    ImFont* uiFont = ImGui::GetFont();

    const gamedata::MetricDef* inlineMetricDef =
        (secDef.row.inline_metric.has_value() && !secDef.row.inline_metric->empty())
            ? gameData.findMetric(*secDef.row.inline_metric)
            : nullptr;

    ImGui::PushID(panelSlot * 1024 + static_cast<int>(sectionIdx));
    for (size_t ri = 0; ri < groups.size(); ++ri) {
        const GroupBreakdownRow& row = groups[ri];
        ImGui::PushID(static_cast<int>(ri));

        const ImVec2 rowMin = ImGui::GetCursorScreenPos();
        const float availW = std::max(80.0f, ImGui::GetContentRegionAvail().x);

        const bool clicked = ImGui::Selectable(
            "##gb_row", false, ImGuiSelectableFlags_AllowDoubleClick, ImVec2(availW, rowH));
        const bool doubleClicked = clicked && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
        if (clicked && !row.node_ids.empty()) {
            if (doubleClicked) {
                selectNodes(row.node_ids, /*append=*/false);
                if (row.node_ids.size() == 1) {
                    focusNode(row.node_ids.front(), /*zoomToFit=*/true);
                } else {
                    fitSelection();
                }
            } else {
                selectNodes(row.node_ids, ImGui::GetIO().KeyShift);
            }
        }

        // Rich cached hover tooltip aggregating all group metrics via aggregateMetricTotals()
        if (ImGui::IsItemHovered()) {
            const GroupBreakdownTooltipData& tip =
                getOrComputeGroupTooltip(panelSlot, sectionIdx, secDef, row);
            ImGui::BeginTooltip();
            if (!row.badge_text.empty()) {
                ImGui::Text("%s [%s] (%zu %s)",
                            row.label.c_str(), row.badge_text.c_str(),
                            tip.total_node_count, tip.total_node_count == 1 ? "node" : "nodes");
            } else {
                ImGui::Text("%s (%zu %s)",
                            row.label.c_str(),
                            tip.total_node_count, tip.total_node_count == 1 ? "node" : "nodes");
            }
            {
                ScopedFont mf(mathFont);
                const std::string exactStr = numfmt::formatNumber(
                    row.exact_machines, m_graph->getDisplayPrecision());
                const std::string roundStr = numfmt::formatNumber(
                    row.rounded_machines, numfmt::DisplayPrecision::Fixed0);
                const char* roundLabel = (secDef.count_rounding == gamedata::CountRoundingMode::CeilSum)
                    ? "ceil_sum" : "sum_ceil";
                ImGui::TextDisabled("Machines: %s exact  /  %s rounded (%s)",
                                    exactStr.c_str(), roundStr.c_str(), roundLabel);
            }

            if (!tip.metrics.empty()) {
                ImGui::Separator();
                for (const auto& mt : tip.metrics) {
                    const gamedata::MetricDef* mdef = gameData.findMetric(mt.metric_id);
                    if (!mdef) continue;
                    const std::string& mLabel = mdef->label.empty() ? mdef->id : mdef->label;
                    if (mt.split_sign) {
                        const std::string netStr = formatMetricValueString(*mdef, mt.net_sum, *m_graph);
                        const std::string posStr = formatMetricValueString(*mdef, mt.positive_sum, *m_graph);
                        const std::string negStr = formatMetricValueString(*mdef, mt.negative_sum, *m_graph);
                        ImGui::TextUnformatted(mLabel.c_str());
                        ImGui::SameLine();
                        ScopedFont mf(mathFont);
                        ImGui::Text("%s (+%s / -%s)", netStr.c_str(), posStr.c_str(), negStr.c_str());
                    } else {
                        const std::string valStr = formatMetricValueString(*mdef, mt.value, *m_graph);
                        ImGui::TextUnformatted(mLabel.c_str());
                        ImGui::SameLine();
                        ScopedFont mf(mathFont);
                        ImGui::TextUnformatted(valStr.c_str());
                    }
                }
            }

            if (!tip.params.empty()) {
                ImGui::Separator();
                for (const auto& ps : tip.params) {
                    ImGui::TextDisabled("%s:", ps.label.c_str());
                    ImGui::SameLine();
                    ImGui::TextUnformatted(ps.value.c_str());
                }
            }

            if (secDef.tooltip.show_nodes && !tip.top_nodes.empty()) {
                ImGui::Separator();
                ImGui::TextDisabled("Contributing Nodes:");
                for (const auto& ne : tip.top_nodes) {
                    ImGui::BulletText("%s", ne.display_name.c_str());
                    ImGui::SameLine();
                    ScopedFont mf(mathFont);
                    const std::string mcStr = numfmt::formatNumber(
                        ne.machine_count, m_graph->getDisplayPrecision());
                    ImGui::TextDisabled("(%s)", mcStr.c_str());
                }
                if (tip.overflow_node_count > 0) {
                    ImGui::TextDisabled("...and %zu more", tip.overflow_node_count);
                }
            }

            ImGui::Separator();
            ImGui::TextDisabled("Click to select · Shift+Click to add · Double-click to fit");
            ImGui::EndTooltip();
        }

        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float padX = 4.0f;
        float xLeft = rowMin.x + padX;
        const float midY = rowMin.y + rowH * 0.5f;

        // 1. Icon
        if (row.icon_mode == gamedata::GroupRowIconMode::NodeIcon ||
            row.icon_mode == gamedata::GroupRowIconMode::Machine) {
            if (const Machine* mach = gameData.findMachine(row.machine_key)) {
                ImTextureID icon = (row.icon_mode == gamedata::GroupRowIconMode::NodeIcon &&
                                    !row.variant_icon_id.empty())
                    ? IconCache::instance().getMachineIcon(m_iconPackageId, *mach, row.variant_icon_id)
                    : IconCache::instance().getMachineIcon(m_iconPackageId, *mach);
                const float iconY = rowMin.y + (rowH - iconSize) * 0.5f;
                dl->AddImage(icon, ImVec2(xLeft, iconY), ImVec2(xLeft + iconSize, iconY + iconSize));
                xLeft += iconSize + 6.0f;
            }
        } else if (row.icon_mode == gamedata::GroupRowIconMode::Param) {
            ImTextureID icon = 0;
            if (!row.icon_option_set.empty() && !row.icon_option_key.empty()) {
                icon = IconCache::instance().getOptionIconIfReady(
                    m_iconPackageId, row.icon_option_set, row.icon_option_key);
            } else if (!row.icon_resource_key.empty()) {
                if (const Resource* res = gameData.findResource(row.icon_resource_key)) {
                    icon = IconCache::instance().getResourceIcon(m_iconPackageId, *res);
                }
            }
            if (icon != 0) {
                const float iconY = rowMin.y + (rowH - iconSize) * 0.5f;
                dl->AddImage(icon, ImVec2(xLeft, iconY), ImVec2(xLeft + iconSize, iconY + iconSize));
                xLeft += iconSize + 6.0f;
            }
        }

        // 2. Right-aligned numeric columns (measured right-to-left in mathFont)
        float xRight = rowMin.x + availW - padX;

        if (secDef.row.show_rounded) {
            const std::string roundText = numfmt::formatNumber(
                row.rounded_machines, numfmt::DisplayPrecision::Fixed0);
            const ImVec2 sz = mathFont
                ? mathFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, roundText.c_str())
                : ImGui::CalcTextSize(roundText.c_str());
            xRight -= sz.x;
            dl->AddText(mathFont, fontSize, ImVec2(xRight, midY - sz.y * 0.5f),
                        ImGui::GetColorU32(pal.textPrimary), roundText.c_str());
            xRight -= 8.0f;
        }

        if (secDef.row.show_exact) {
            const std::string exactText = numfmt::formatNumber(
                row.exact_machines, m_graph->getDisplayPrecision());
            const ImVec2 sz = mathFont
                ? mathFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, exactText.c_str())
                : ImGui::CalcTextSize(exactText.c_str());
            xRight -= sz.x;
            dl->AddText(mathFont, fontSize, ImVec2(xRight, midY - sz.y * 0.5f),
                        ImGui::GetColorU32(pal.textMuted), exactText.c_str());
            xRight -= 8.0f;
        }

        if (inlineMetricDef != nullptr && row.has_inline_metric) {
            const std::string mText = row.inline_metric.has_value
                ? formatMetricValueString(
                      *inlineMetricDef,
                      row.inline_metric.split_sign ? row.inline_metric.net_sum : row.inline_metric.value,
                      *m_graph)
                : std::string("-");
            const ImVec2 sz = mathFont
                ? mathFont->CalcTextSizeA(fontSize * 0.92f, FLT_MAX, 0.0f, mText.c_str())
                : ImGui::CalcTextSize(mText.c_str());
            xRight -= sz.x;
            dl->AddText(mathFont, fontSize * 0.92f, ImVec2(xRight, midY - sz.y * 0.5f),
                        ImGui::GetColorU32(pal.textMuted), mText.c_str());
            xRight -= 8.0f;
        }

        // 3. Optional Badge Pill placed right after label (only if horizontal budget allows)
        float badgeTotalW = 0.0f;
        ImVec2 badgeTextSize(0.0f, 0.0f);
        ImTextureID badgeOptIcon = 0;
        const float badgeMiniIcon = std::max(11.0f, badgeFontSize);
        if (!row.badge_text.empty()) {
            badgeTextSize = uiFont
                ? uiFont->CalcTextSizeA(badgeFontSize, FLT_MAX, 0.0f, row.badge_text.c_str())
                : ImGui::CalcTextSize(row.badge_text.c_str());
            if (!row.badge_option_set.empty() && !row.badge_option_key.empty()) {
                badgeOptIcon = IconCache::instance().getOptionIconIfReady(
                    m_iconPackageId, row.badge_option_set, row.badge_option_key);
            }
            const float extraIconW = (badgeOptIcon != 0) ? (badgeMiniIcon + 3.0f) : 0.0f;
            badgeTotalW = badgeTextSize.x + extraIconW + 10.0f;
        }

        const ImVec2 labelSize = uiFont
            ? uiFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, row.label.c_str())
            : ImGui::CalcTextSize(row.label.c_str());
        const bool drawBadge = (badgeTotalW > 0.0f) && (xLeft + 28.0f + badgeTotalW + 6.0f < xRight);
        const float labelMaxX = drawBadge
            ? std::min(xLeft + labelSize.x, xRight - badgeTotalW - 6.0f)
            : std::max(xLeft, xRight - 4.0f);

        const ImVec4 labelClip(xLeft, rowMin.y, std::max(xLeft, labelMaxX), rowMin.y + rowH);
        dl->AddText(uiFont, fontSize, ImVec2(xLeft, midY - labelSize.y * 0.5f),
                    ImGui::GetColorU32(pal.textPrimary),
                    row.label.c_str(), nullptr, 0.0f, &labelClip);

        if (drawBadge) {
            const float bx = labelMaxX + 5.0f;
            const float pillH = badgeTextSize.y + 3.0f;
            const float by = midY - pillH * 0.5f;
            ImVec4 accent = pal.textMuted;
            ImVec4 bgCol = pal.frameBg;
            ImVec4 borderCol = pal.borderStrong;
            ImVec4 parsed;
            if (parseHexColorRgb(row.badge_color, parsed)) {
                bgCol = ImVec4(parsed.x, parsed.y, parsed.z, pal.isDark ? 0.24f : 0.16f);
                borderCol = ImVec4(parsed.x, parsed.y, parsed.z, 0.72f);
                if (pal.isDark) {
                    accent = ImVec4(
                        std::min(1.0f, parsed.x * 0.75f + 0.25f),
                        std::min(1.0f, parsed.y * 0.75f + 0.25f),
                        std::min(1.0f, parsed.z * 0.75f + 0.25f),
                        1.0f);
                } else {
                    accent = ImVec4(parsed.x * 0.65f, parsed.y * 0.65f, parsed.z * 0.65f, 1.0f);
                }
            }
            dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + badgeTotalW, by + pillH),
                              ImGui::GetColorU32(bgCol), 3.0f);
            dl->AddRect(ImVec2(bx, by), ImVec2(bx + badgeTotalW, by + pillH),
                        ImGui::GetColorU32(borderCol), 3.0f, 0, 1.0f);
            float tx = bx + 5.0f;
            if (badgeOptIcon != 0) {
                const float iy = midY - badgeMiniIcon * 0.5f;
                dl->AddImage(badgeOptIcon, ImVec2(tx, iy), ImVec2(tx + badgeMiniIcon, iy + badgeMiniIcon));
                tx += badgeMiniIcon + 3.0f;
            }
            dl->AddText(uiFont, badgeFontSize, ImVec2(tx, midY - badgeTextSize.y * 0.5f),
                        ImGui::GetColorU32(accent), row.badge_text.c_str());
        }

        ImGui::PopID();
    }
    ImGui::PopID();
}

void FactoryNodeEditor::drawNodeListBlock(
    const gamedata::PanelSectionDef& secDef,
    const std::vector<NodeListRow>& rows,
    int panelSlot,
    size_t sectionIdx) {
    const auto& gameData = m_graph->getGameData();
    const theme::ThemePalette& pal = theme::getActiveThemePalette();

    if (rows.empty()) {
        ImGui::TextDisabled("No matching nodes in current scope.");
        return;
    }

    const float fontSize = ImGui::GetFontSize();
    const float rowH = std::max(22.0f, fontSize + 6.0f);
    const float iconSize = std::max(14.0f, fontSize * 0.95f);
    ImFont* mathFont = FontRegistry::resolveMathFont();
    ImFont* uiFont = ImGui::GetFont();

    const size_t colCount = secDef.columns.size();
    const float childH = std::min(260.0f, static_cast<float>(rows.size()) * rowH + 8.0f);

    std::unordered_set<uint64_t> selectedSet(m_selectedNodeIds.begin(), m_selectedNodeIds.end());

    ImGui::PushID(panelSlot * 1024 + static_cast<int>(sectionIdx));
    if (ImGui::BeginChild("##node_list_rows", ImVec2(0.0f, childH), ImGuiChildFlags_None)) {
        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(rows.size()), rowH);
        while (clipper.Step()) {
            for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                const NodeListRow& row = rows[static_cast<size_t>(i)];
                const bool isSel = selectedSet.contains(row.node_id);

                ImGui::PushID(static_cast<int>(row.node_id));
                const ImVec2 rowMin = ImGui::GetCursorScreenPos();
                const float availW = std::max(80.0f, ImGui::GetContentRegionAvail().x);

                const bool clicked = ImGui::Selectable(
                    "##nl_row", isSel, ImGuiSelectableFlags_AllowDoubleClick, ImVec2(availW, rowH));
                const bool doubleClicked = clicked && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
                if (clicked) {
                    if (ImGui::GetIO().KeyShift) {
                        selectNodes({row.node_id}, /*append=*/true);
                    } else {
                        focusNode(row.node_id, /*zoomToFit=*/doubleClicked);
                    }
                }

                if (ImGui::IsItemHovered() && !row.machine_name.empty()) {
                    ImGui::SetTooltip("%s (%s)", row.display_name.c_str(), row.machine_name.c_str());
                }

                ImDrawList* dl = ImGui::GetWindowDrawList();
                const float padX = 4.0f;
                float xLeft = rowMin.x + padX;
                const float midY = rowMin.y + rowH * 0.5f;

                if (const Machine* mach = gameData.findMachine(row.machine_key)) {
                    ImTextureID icon = row.variant_icon_id.empty()
                        ? IconCache::instance().getMachineIcon(m_iconPackageId, *mach)
                        : IconCache::instance().getMachineIcon(m_iconPackageId, *mach, row.variant_icon_id);
                    const float iconY = rowMin.y + (rowH - iconSize) * 0.5f;
                    dl->AddImage(icon, ImVec2(xLeft, iconY), ImVec2(xLeft + iconSize, iconY + iconSize));
                    xLeft += iconSize + 6.0f;
                }

                // Draw configured columns right-to-left in mathFont
                float xRight = rowMin.x + availW - padX;
                for (size_t ci = colCount; ci-- > 0;) {
                    if (ci >= row.cells.size()) continue;
                    const NodeListMetricCell& cell = row.cells[ci];
                    std::string cellText = "-";
                    ImVec4 textCol = pal.textMuted;
                    if (cell.column_id == "machine_count") {
                        cellText = numfmt::formatNumber(cell.value, m_graph->getDisplayPrecision());
                        textCol = pal.textPrimary;
                    } else if (cell.is_error) {
                        cellText = "ERR";
                        textCol = pal.statusError;
                    } else if (cell.has_value) {
                        if (const gamedata::MetricDef* mdef = gameData.findMetric(cell.column_id)) {
                            cellText = formatMetricValueString(*mdef, cell.value, *m_graph);
                            textCol = (ci == colCount - 1) ? pal.textPrimary : pal.textMuted;
                        }
                    }
                    const ImVec2 sz = mathFont
                        ? mathFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, cellText.c_str())
                        : ImGui::CalcTextSize(cellText.c_str());
                    xRight -= sz.x;
                    dl->AddText(mathFont, fontSize, ImVec2(xRight, midY - sz.y * 0.5f),
                                ImGui::GetColorU32(textCol), cellText.c_str());
                    xRight -= 10.0f;
                }

                const ImVec2 nameSize = uiFont
                    ? uiFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, row.display_name.c_str())
                    : ImGui::CalcTextSize(row.display_name.c_str());
                const ImVec4 clipRect(xLeft, rowMin.y, std::max(xLeft, xRight), rowMin.y + rowH);
                dl->AddText(uiFont, fontSize, ImVec2(xLeft, midY - nameSize.y * 0.5f),
                            ImGui::GetColorU32(pal.textPrimary),
                            row.display_name.c_str(), nullptr, 0.0f, &clipRect);

                ImGui::PopID();
            }
        }
    }
    ImGui::EndChild();
    ImGui::PopID();
}

void FactoryNodeEditor::drawTotalsScopeBar(const char* idPrefix) {
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const size_t selCount = m_selectedNodeIds.size();

    ImGui::PushID(idPrefix);
    auto scopeBtn = [&](const char* label, TotalsScope target, bool disabled, bool highlightHint) {
        const bool active = (!disabled && m_totalsScope == target);
        if (disabled) {
            ImGui::BeginDisabled();
        }
        int styleColors = 0;
        if (active) {
            ImGui::PushStyleColor(ImGuiCol_Button, pal.accent);
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, pal.accentHover);
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, pal.accentActive);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
            styleColors = 4;
        } else if (highlightHint) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(pal.accent.x, pal.accent.y, pal.accent.z, 0.22f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(pal.accent.x, pal.accent.y, pal.accent.z, 0.35f));
            ImGui::PushStyleColor(ImGuiCol_ButtonActive, ImVec4(pal.accent.x, pal.accent.y, pal.accent.z, 0.45f));
            styleColors = 3;
        }
        if (ImGui::SmallButton(label) && !disabled) {
            setTotalsScope(target);
        }
        if (styleColors > 0) {
            ImGui::PopStyleColor(styleColors);
        }
        if (disabled) {
            ImGui::EndDisabled();
            if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("Subgraph scope activates with the upcoming Subgraphs milestone.");
            }
        }
    };

    scopeBtn("Project##sc_proj", TotalsScope::Project, /*disabled=*/false, /*highlightHint=*/false);
    ImGui::SameLine(0.0f, 4.0f);
    scopeBtn("Subgraph##sc_sub", TotalsScope::Subgraph, /*disabled=*/true, /*highlightHint=*/false);
    ImGui::SameLine(0.0f, 4.0f);
    char selLabel[64];
    std::snprintf(selLabel, sizeof(selLabel), "Selection (%zu)##sc_sel", selCount);
    scopeBtn(selLabel, TotalsScope::Selection, /*disabled=*/false,
             /*highlightHint=*/(m_totalsScope == TotalsScope::Project && selCount > 0));

    if (m_totalsScope == TotalsScope::Selection && selCount == 0) {
        ImGui::TextDisabled("No nodes selected.");
        ImGui::SameLine();
        if (ImGui::SmallButton("Show Project##sc_back_proj")) {
            setTotalsScope(TotalsScope::Project);
        }
    }
    ImGui::Separator();
    ImGui::PopID();
}

void FactoryNodeEditor::drawScopedPanelSections(
    int panelSlot,
    const std::vector<gamedata::PanelSectionDef>& sectionDefs,
    const ScopedTotalsResult& evaluated) {
    if (sectionDefs.empty()) {
        ImGui::TextDisabled("No sections configured.");
        return;
    }

    const size_t count = std::min(sectionDefs.size(), evaluated.sections.size());
    for (size_t i = 0; i < count; ++i) {
        const gamedata::PanelSectionDef& secDef = sectionDefs[i];
        const EvaluatedPanelSection& evalSec = evaluated.sections[i];

        char hdrBuf[160];
        std::snprintf(hdrBuf, sizeof(hdrBuf), "%s###panel_%d_sec_%zu",
                      secDef.title.empty() ? "Section" : secDef.title.c_str(),
                      panelSlot, i);
        const ImGuiTreeNodeFlags flags = secDef.default_open
            ? ImGuiTreeNodeFlags_DefaultOpen
            : ImGuiTreeNodeFlags_None;

        if (ImGui::CollapsingHeader(hdrBuf, flags)) {
            ImGui::PushID(static_cast<int>(i));
            switch (secDef.kind) {
                case gamedata::PanelBlockKind::MetricsSummary: {
                    char tblId[64];
                    std::snprintf(tblId, sizeof(tblId), "##metrics_%d_%zu", panelSlot, i);
                    drawMetricsSummaryBlock(evalSec.metrics, tblId);
                    break;
                }
                case gamedata::PanelBlockKind::ResourceBalance:
                    drawResourceBalanceBlock(secDef, evalSec.balance, panelSlot, i);
                    break;
                case gamedata::PanelBlockKind::GroupBreakdown:
                    drawGroupBreakdownBlock(secDef, evalSec.groups, panelSlot, i);
                    break;
                case gamedata::PanelBlockKind::GlobalsGroup:
                    drawProjectGlobalsSection(
                        secDef.has_explicit_globals ? &secDef.globals : nullptr,
                        /*showResetButton=*/false);
                    break;
                case gamedata::PanelBlockKind::NodeList:
                    drawNodeListBlock(secDef, evalSec.nodes, panelSlot, i);
                    break;
            }
            ImGui::Spacing();
            ImGui::PopID();
        }
    }
}

void FactoryNodeEditor::drawGraphTotalsSection() {
    ensureTotalsCacheFresh();
    drawScopedPanelSections(-1, m_resolvedTotalsSectionDefs, m_totalsCache.data);
}

void FactoryNodeEditor::drawTotalsPanel() {
    drawTotalsScopeBar("##totals_scope");
    drawGraphTotalsSection();
}

void FactoryNodeEditor::drawCustomPanel(size_t panelIndex) {
    if (!m_graph) return;
    const auto& panels = m_graph->getGameData().panels;
    if (panelIndex >= panels.size()) return;

    const gamedata::CustomPanelDef& panel = panels[panelIndex];
    bool hasScopedBlocks = false;
    for (const auto& sec : panel.sections) {
        if (sec.kind != gamedata::PanelBlockKind::GlobalsGroup) {
            hasScopedBlocks = true;
            break;
        }
    }
    if (hasScopedBlocks) {
        char scopeId[64];
        std::snprintf(scopeId, sizeof(scopeId), "##pack_panel_scope_%zu", panelIndex);
        drawTotalsScopeBar(scopeId);
    }
    ensureCustomPanelCacheFresh(panelIndex);
    drawScopedPanelSections(static_cast<int>(panelIndex), panel.sections,
                            m_customPanelCaches[panelIndex].data);
}

void FactoryNodeEditor::drawNodePropertiesSection(uint64_t nodeId) {
    const Node* node = m_graph->getNode(nodeId);
    if (!node) {
        ImGui::TextDisabled("Node not found.");
        return;
    }

    const auto& gameData = m_graph->getGameData();
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const Machine* mach = gameData.findMachine(node->machine_key);
    const Recipe* rec = gameData.findRecipe(node->selected_recipe_key);
    const gamedata::NodeEval* nodeEval = m_graph->getNodeEval(nodeId);
    const gamedata::NodeMetricsResult* nodeMetrics = m_solver->getNodeMetrics(nodeId);

    ImGui::PushID("##props_node");

    // 1. Header: Dynamic machine icon + node name + status pill + quick Mute toggle
    const float headerIconSize = std::max(24.0f, ImGui::GetFontSize() * 1.45f);
    if (mach) {
        const std::string variantId = resolveNodeMachineVariantIconId(*m_graph, *node);
        ImTextureID icon = variantId.empty()
            ? IconCache::instance().getMachineIcon(m_iconPackageId, *mach)
            : IconCache::instance().getMachineIcon(m_iconPackageId, *mach, variantId);
        ImGui::Image(icon, ImVec2(headerIconSize, headerIconSize));
        ImGui::SameLine();
    }

    const float muteBtnSize = std::max(20.0f, ImGui::GetFrameHeight());
    const float headerTextWidth = std::max(60.0f, ImGui::GetContentRegionAvail().x - muteBtnSize - ImGui::GetStyle().ItemSpacing.x);
    ImGui::BeginGroup();
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + headerTextWidth);
    ImGui::TextUnformatted(node->name.c_str());
    ImGui::PopTextWrapPos();

    gamedata::EvalStatus evalStatus = nodeEval ? nodeEval->status : gamedata::EvalStatus::OK;
    if (node->is_unresolved) evalStatus = gamedata::EvalStatus::ERROR;
    if (node->muted) {
        drawStatusPill("MUTED", pal.statusMuted);
    } else if (node->is_unresolved) {
        drawStatusPill("UNRESOLVED", pal.statusError);
    } else if (evalStatus != gamedata::EvalStatus::OK) {
        drawStatusPill(evalStatusLabel(evalStatus), evalStatusColor(evalStatus));
    } else {
        drawStatusPill("OK", pal.statusOk);
    }
    ImGui::EndGroup();

    ImGui::SameLine();
    const float rightX = ImGui::GetWindowContentRegionMax().x - muteBtnSize;
    if (rightX > ImGui::GetCursorPosX()) {
        ImGui::SetCursorPosX(rightX);
    }
    if (ui_icons::muteToggleButton(
            "##header_mute_btn",
            node->muted,
            muteBtnSize,
            ImGui::GetColorU32(pal.statusWarning),
            ImGui::GetColorU32(pal.textMuted))) {
        executeCommand(std::make_unique<ToggleNodeMutedCommand>(node->id, node->muted, !node->muted));
        node = m_graph->getNode(nodeId);
        if (!node) {
            ImGui::PopID();
            return;
        }
        nodeEval = m_graph->getNodeEval(nodeId);
        nodeMetrics = m_solver->getNodeMetrics(nodeId);
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(node->muted ? "Unmute Node (M)" : "Mute Node (M)");
    }

    ImGui::Separator();

    // 2. Recipe Row
    if (rec) {
        ImGui::TextDisabled("Recipe:");
        ImGui::SameLine();
        ImGui::TextUnformatted(rec->name.empty() ? rec->id.c_str() : rec->name.c_str());
        const double craftTime = (nodeEval && nodeEval->craft_time_s > 0.0)
            ? nodeEval->craft_time_s
            : rec->time_seconds;
        if (craftTime > 0.0) {
            ImGui::SameLine();
            ScopedFont mf(FontRegistry::resolveMathFont());
            const std::string timeStr = "(" + numfmt::formatNumber(craftTime, m_graph->getDisplayPrecision()) + "s)";
            ImGui::TextDisabled("%s", timeStr.c_str());
        }
    }

    // 3. Machine Row (clipped selector + vector star preferred toggle)
    ImGui::TextDisabled("Machine:");
    drawMachineSelectorRow(*node, 0.0f, "##pref_machine_insp");
    node = m_graph->getNode(nodeId);
    if (!node) {
        ImGui::PopID();
        return;
    }
    nodeEval = m_graph->getNodeEval(nodeId);
    nodeMetrics = m_solver->getNodeMetrics(nodeId);

    ImGui::Spacing();

    // 4. Machine Count & Constraint Row
    const std::string countStr = numfmt::formatNumber(node->machine_count, m_graph->getDisplayPrecision());
    ImGui::TextDisabled("Count:");
    ImGui::SameLine();
    {
        ScopedFont mf(FontRegistry::resolveMathFont());
        ImGui::TextUnformatted(countStr.c_str());
    }

    bool mutedVal = node->muted;
    if (ImGui::Checkbox("Muted (M)##node_muted", &mutedVal) && mutedVal != node->muted) {
        executeCommand(std::make_unique<ToggleNodeMutedCommand>(node->id, node->muted, mutedVal));
        node = m_graph->getNode(nodeId);
        if (!node) {
            ImGui::PopID();
            return;
        }
        nodeEval = m_graph->getNodeEval(nodeId);
        nodeMetrics = m_solver->getNodeMetrics(nodeId);
    }

    ImGui::TextDisabled("Machine Constraint:");
    {
        MathInputConfig mcfg;
        mcfg.label = "##inspector_machine_constraint";
        mcfg.width = -FLT_MIN;
        mcfg.stored_formula = node->machine_constraint_expr;
        mcfg.edit_formula = node->machine_constraint_expr;
        mcfg.display_value_text = (node->machine_constraint >= 0.0)
            ? numfmt::formatNumber(node->machine_constraint, m_graph->getDisplayPrecision())
            : std::string{};
        mcfg.stored_error = node->machine_constraint_error;
        mcfg.placeholder = "Unlimited";
        mcfg.eval_options.allow_negative = false;
        mcfg.display_precision = m_graph->getDisplayPrecision();
        mcfg.allow_empty = true;
        mcfg.show_inline_preview = true;

        MathInputResult mres = drawMathInput(m_inspectorMachineMathSession, mcfg);
        if (mres.hovered && !mres.tooltip_addition.empty()) {
            ImGui::SetTooltip("%s", mres.tooltip_addition.c_str());
        }
        if (mres.committed && mres.valid && mres.current_text != node->machine_constraint_expr) {
            executeCommand(std::make_unique<SetNodeMachineConstraintCommand>(
                node->id, node->machine_constraint_expr, mres.current_text));
            node = m_graph->getNode(nodeId);
            if (!node) {
                ImGui::PopID();
                return;
            }
            nodeEval = m_graph->getNodeEval(nodeId);
            nodeMetrics = m_solver->getNodeMetrics(nodeId);
        }

        const ConstraintMode resolvedMode = m_solver->getResolvedNodeConstraintMode(node->id);
        std::string modePreview;
        if (node->machine_constraint_mode == ConstraintMode::AUTO) {
            modePreview = (resolvedMode != ConstraintMode::AUTO)
                ? (std::string("Auto (") + constraintModeToString(resolvedMode) + ")")
                : "Auto";
        } else {
            modePreview = constraintModeToString(node->machine_constraint_mode);
        }
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##inspector_machine_mode", modePreview.c_str())) {
            const std::string autoLbl = (resolvedMode != ConstraintMode::AUTO)
                ? (std::string("Auto (") + constraintModeToString(resolvedMode) + ")")
                : "Auto";
            auto modeItem = [&](const char* lbl, ConstraintMode mode, bool disabled) {
                const bool sel = (node->machine_constraint_mode == mode);
                ImGui::BeginDisabled(disabled);
                if (ImGui::Selectable(lbl, sel) && !sel) {
                    executeCommand(std::make_unique<SetNodeMachineConstraintCommand>(
                        node->id, node->machine_constraint_expr, node->machine_constraint_expr,
                        node->machine_constraint_mode, mode));
                }
                ImGui::EndDisabled();
                if (disabled && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                    ImGui::SetTooltip("Push requires a numeric machine count (>= 0)");
                }
                if (sel) ImGui::SetItemDefaultFocus();
            };
            modeItem(autoLbl.c_str(), ConstraintMode::AUTO, false);
            modeItem("Limit (Cap)", ConstraintMode::LIMIT, false);
            modeItem("Target (Pull)", ConstraintMode::TARGET, false);
            modeItem("Push (Force Downstream)", ConstraintMode::PUSH, node->machine_constraint < 0.0);
            ImGui::EndCombo();
            node = m_graph->getNode(nodeId);
            if (!node) {
                ImGui::PopID();
                return;
            }
        }
        const double sat = m_solver->getNodeGoalSaturation(node->id);
        if (sat >= 0.0) {
            ScopedFont mf(FontRegistry::resolveMathFont());
            if (m_solver->isNodeGoalBottlenecked(node->id)) {
                ImGui::TextColored(pal.statusBottleneck,
                                   "Saturation: %.1f%% (Bottlenecked)", sat * 100.0);
            } else {
                ImGui::TextColored(pal.statusOk,
                                   "Saturation: %.1f%%", sat * 100.0);
            }
        }
    }

    // 5. Diagnostics & Setup
    if (nodeEval && !nodeEval->messages.empty()) {
        ImGui::Spacing();
        for (const auto& msg : nodeEval->messages) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(evalStatusColor(msg.severity), "%s: %s",
                               evalStatusLabel(msg.severity), msg.text.c_str());
            ImGui::PopTextWrapPos();
        }
    }
    if (nodeMetrics && !nodeMetrics->messages.empty()) {
        for (const auto& msg : nodeMetrics->messages) {
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(evalStatusColor(msg.severity), "%s: %s",
                               evalStatusLabel(msg.severity), msg.text.c_str());
            ImGui::PopTextWrapPos();
        }
    }

    if (rec && !rec->setup.empty()) {
        ImGui::Spacing();
        ImGui::TextDisabled("Setup");
        ImGui::Separator();
        const float setupIconSize = ImGui::GetFontSize();
        for (const auto& item : rec->setup) {
            if (const Resource* res = gameData.findResource(item.resource)) {
                ImTextureID resIcon = IconCache::instance().getResourceIcon(m_iconPackageId, *res);
                ImGui::Image(resIcon, ImVec2(setupIconSize, setupIconSize));
                ImGui::SameLine();
            }
            ImGui::TextUnformatted(getResourceDisplayName(gameData, item.resource).c_str());
            ImGui::SameLine();
            {
                ScopedFont mf(FontRegistry::resolveMathFont());
                const std::string qtyStr = "x" + formatDoubleScalar("%.4g", item.amount);
                ImGui::TextDisabled("%s", qtyStr.c_str());
            }
        }
    }

    // 6. Parameters
    ImGui::Spacing();
    drawNodeParameters(nodeId, /*onlyBodyPlacement=*/false, /*inNodeBody=*/false, -FLT_MIN, nullptr);

    // Parameter edits inside drawNodeParameters can re-evaluate and re-solve, invalidating cached pointers.
    node = m_graph->getNode(nodeId);
    nodeEval = m_graph->getNodeEval(nodeId);
    nodeMetrics = m_solver->getNodeMetrics(nodeId);
    evalStatus = nodeEval ? nodeEval->status : gamedata::EvalStatus::OK;
    if (node && node->is_unresolved) evalStatus = gamedata::EvalStatus::ERROR;

    // 7. Node Metrics (tabular right-aligned)
    if (node && nodeMetrics && !node->muted &&
        evalStatus != gamedata::EvalStatus::BLOCKED && evalStatus != gamedata::EvalStatus::ERROR) {
        std::vector<std::pair<const gamedata::MetricDef*, const gamedata::EvaluatedNodeMetric*>> activeMetrics;
        for (const auto& mdef : gameData.metrics) {
            const auto* nm = nodeMetrics->findMetric(mdef.id);
            if (nm && nm->enabled) {
                activeMetrics.emplace_back(&mdef, nm);
            }
        }
        if (!activeMetrics.empty()) {
            ImGui::Spacing();
            ImGui::TextDisabled("Node Metrics");
            ImGui::Separator();
            if (ImGui::BeginTable("##node_metrics_table", 2,
                                  ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_RowBg)) {
                ImGui::TableSetupColumn("Metric", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthFixed);
                for (const auto& [mdef, nm] : activeMetrics) {
                    const std::string mLabel = mdef->label.empty() ? mdef->id : mdef->label;
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(mLabel.c_str());
                    ImGui::TableNextColumn();
                    if (nm->status == gamedata::EvalStatus::ERROR) {
                        ImGui::TextColored(pal.statusError, "Error");
                        if (!nm->error_message.empty() && ImGui::IsItemHovered()) {
                            ImGui::SetTooltip("%s", nm->error_message.c_str());
                        }
                    } else {
                        const std::string valStr = formatMetricValueString(*mdef, nm->value, *m_graph);
                        ScopedFont mf(FontRegistry::resolveMathFont());
                        const float availW = ImGui::GetContentRegionAvail().x;
                        const float textW = ImGui::CalcTextSize(valStr.c_str()).x;
                        if (textW < availW) {
                            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + (availW - textW));
                        }
                        ImGui::TextUnformatted(valStr.c_str());
                    }
                }
                ImGui::EndTable();
            }
        }
    }

    ImGui::PopID();
}

void FactoryNodeEditor::drawMultiNodeInspectorSection() {
    ensureSharedInspectorCacheFresh();
    const SharedInspectorData& shared = m_cachedSharedInspector;
    const auto& gameData = m_graph->getGameData();
    const float fontSize = ImGui::GetFontSize();

    ImGui::PushID("##bulk_inspector");

    // 1. Header: count + bulk Mute / Unmute All toggle
    {
        ScopedFont mf(FontRegistry::resolveMathFont());
        ImGui::Text("%zu", shared.valid_node_ids.size());
    }
    ImGui::SameLine();
    ImGui::TextUnformatted("nodes selected");

    const char* muteLabel = shared.any_unmuted ? "Mute All (M)##bulk_mute" : "Unmute All (M)##bulk_mute";
    if (ImGui::SmallButton(muteLabel)) {
        toggleMuteSelectedNodes();
        ImGui::PopID();
        return;
    }

    ImGui::Separator();

    // 2. Common Machine Selector (when all selected nodes share >= 1 compatible visible machine)
    if (shared.common_machines.size() > 1 ||
        (!shared.common_machines.empty() && !shared.machine_is_uniform)) {
        ImGui::TextDisabled("Machine (Shared):");
        std::string preview = "<Mixed>";
        if (shared.machine_is_uniform) {
            if (const Machine* mach = gameData.findMachine(shared.uniform_machine_key)) {
                preview = mach->name;
            } else {
                preview = shared.uniform_machine_key;
            }
        }
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::BeginCombo("##bulk_machine_selector", preview.c_str())) {
            std::vector<const Machine*> machines;
            machines.reserve(shared.common_machines.size());
            int selectedIdx = -1;
            for (const std::string& mKey : shared.common_machines) {
                const Machine* mach = gameData.findMachine(mKey);
                if (!mach) continue;
                if (shared.machine_is_uniform && shared.uniform_machine_key == mKey) {
                    selectedIdx = static_cast<int>(machines.size());
                }
                machines.push_back(mach);
            }

            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(machines.size()));
            if (selectedIdx >= 0) {
                clipper.IncludeItemByIndex(selectedIdx);
            }
            while (clipper.Step()) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    const Machine& mach = *machines[static_cast<size_t>(i)];
                    const bool isSel = shared.machine_is_uniform && (shared.uniform_machine_key == mach.id);
                    ImGui::PushID(mach.id.c_str());
                    ImGui::Image(
                        IconCache::instance().getMachineIcon(m_iconPackageId, mach),
                        ImVec2(fontSize, fontSize));
                    ImGui::SameLine();
                    if (ImGui::Selectable(mach.name.c_str(), isSel)) {
                        if (auto cmd = buildBulkChangeMachineCommand(*m_graph, shared.valid_node_ids, mach.id)) {
                            executeCommand(std::move(cmd));
                        }
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Speed: %.2fx", mach.speed);
                    }
                    if (isSel) ImGui::SetItemDefaultFocus();
                    ImGui::PopID();
                }
            }
            ImGui::EndCombo();
        }
        ImGui::Spacing();
    }

    // 3. Shared Parameters (grouped by ui.group)
    if (shared.shared_params.empty()) {
        ImGui::TextDisabled("No shared editable parameters across selected nodes.");
    } else {
        ImGui::PushID("##bulk_params");
        std::vector<std::string> groupOrder;
        std::unordered_map<std::string, std::vector<size_t>> grouped;
        for (size_t i = 0; i < shared.shared_params.size(); ++i) {
            const std::string& grp = shared.shared_params[i].def->ui.group;
            if (!grouped.contains(grp)) {
                groupOrder.push_back(grp);
            }
            grouped[grp].push_back(i);
        }

        // Snapshot IDs because executing a command can refresh m_cachedSharedInspector.
        const std::vector<uint64_t> targetIds = shared.valid_node_ids;
        bool executedBulkEdit = false;

        for (size_t gi = 0; gi < groupOrder.size() && !executedBulkEdit; ++gi) {
            const std::string& grp = groupOrder[gi];
            if (!grp.empty()) {
                if (gi > 0) ImGui::Spacing();
                ImGui::TextDisabled("%s", grp.c_str());
                ImGui::Separator();
            }
            for (size_t idx : grouped[grp]) {
                if (executedBulkEdit) break;
                const SharedParamInfo& sp = shared.shared_params[idx];
                const gamedata::ParameterDef& pdef = *sp.def;
                const std::string baseLabel = pdef.label.empty() ? pdef.id : pdef.label;
                const std::string fullLabel = pdef.unit.empty() ? baseLabel : (baseLabel + " (" + pdef.unit + ")");

                ImGui::PushID(pdef.id.c_str());
                switch (pdef.type) {
                    case gamedata::ParameterType::Number:
                    case gamedata::ParameterType::Int: {
                        const bool isInt = (pdef.type == gamedata::ParameterType::Int);
                        ImGui::TextUnformatted(fullLabel.c_str());
                        MathInputConfig mcfg;
                        mcfg.label = "##bulk_val";
                        mcfg.width = -FLT_MIN;
                        if (sp.is_uniform && sp.uniform_value.isNumber()) {
                            const double v = sp.uniform_value.asNumber();
                            mcfg.stored_formula = sp.has_uniform_formula
                                ? sp.uniform_formula
                                : expr::formatNumberAsFormula(v, isInt);
                            mcfg.edit_formula = mcfg.stored_formula;
                            mcfg.display_value_text = isInt
                                ? std::to_string(std::llround(v))
                                : numfmt::formatNumber(v, m_graph->getDisplayPrecision());
                        } else {
                            mcfg.placeholder = "<Mixed>";
                        }
                        mcfg.eval_options.integer_mode = isInt;
                        mcfg.eval_options.allow_negative = !sp.has_min || (sp.min_val < 0.0);
                        mcfg.eval_options.min_value = sp.has_min ? std::optional<double>(sp.min_val) : std::nullopt;
                        mcfg.eval_options.max_value = sp.has_max ? std::optional<double>(sp.max_val) : std::nullopt;
                        mcfg.display_precision = m_graph->getDisplayPrecision();
                        mcfg.preview_unit_suffix = pdef.unit;
                        mcfg.allow_empty = false;
                        mcfg.show_inline_preview = true;

                        MathInputResult mres = drawMathInput(m_bulkParamMathSession, mcfg);
                        if (mres.hovered && !mres.tooltip_addition.empty()) {
                            ImGui::SetTooltip("%s", mres.tooltip_addition.c_str());
                        }
                        if (mres.committed && mres.valid && !mres.is_empty) {
                            if (auto cmd = buildBulkChangeParamFormulaCommand(
                                    *m_graph, targetIds, pdef.id, mres.current_text)) {
                                executeCommand(std::move(cmd));
                                executedBulkEdit = true;
                            }
                        }
                        break;
                    }
                    case gamedata::ParameterType::Bool: {
                        bool val = sp.is_uniform && sp.uniform_value.isBool() && sp.uniform_value.asBool();
                        if (!sp.is_uniform) {
                            ImGui::PushItemFlag(ImGuiItemFlags_MixedValue, true);
                        }
                        const bool toggled = ImGui::Checkbox(fullLabel.c_str(), &val);
                        if (!sp.is_uniform) {
                            ImGui::PopItemFlag();
                        }
                        if (toggled) {
                            const bool targetBool = sp.is_uniform ? val : true;
                            if (auto cmd = buildBulkChangeParamCommand(
                                    *m_graph, targetIds, pdef.id, gamedata::ParamValue::boolean(targetBool))) {
                                executeCommand(std::move(cmd));
                                executedBulkEdit = true;
                            }
                        }
                        break;
                    }
                    case gamedata::ParameterType::Enum: {
                        const gamedata::OptionSet* os = gameData.findOptionSet(pdef.option_set);
                        std::string preview = "<Mixed>";
                        if (sp.is_uniform && sp.uniform_value.isString()) {
                            preview = getOptionDisplayLabel(os, sp.uniform_value.asString());
                        }
                        ImGui::TextUnformatted(fullLabel.c_str());
                        ImGui::SetNextItemWidth(-FLT_MIN);
                        if (ImGui::BeginCombo("##bulk_val", preview.c_str())) {
                            ImGuiListClipper clipper;
                            clipper.Begin(static_cast<int>(sp.allowed_options.size()));
                            while (clipper.Step()) {
                                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                                    const std::string& optKey = sp.allowed_options[static_cast<size_t>(i)];
                                    const std::string optLbl = getOptionDisplayLabel(os, optKey);
                                    const bool sel = sp.is_uniform && sp.uniform_value.isString() &&
                                                     sp.uniform_value.asString() == optKey;
                                    ImGui::PushID(optKey.c_str());
                                    if (ImTextureID optIcon = IconCache::instance().getOptionIconIfReady(
                                            m_iconPackageId, pdef.option_set, optKey);
                                        optIcon != 0) {
                                        ImGui::Image(optIcon, ImVec2(fontSize, fontSize));
                                        ImGui::SameLine();
                                    } else {
                                        (void)IconCache::instance().getOptionIcon(
                                            m_iconPackageId, pdef.option_set, optKey);
                                    }
                                    if (ImGui::Selectable(optLbl.c_str(), sel)) {
                                        if (auto cmd = buildBulkChangeParamCommand(
                                                *m_graph, targetIds, pdef.id,
                                                gamedata::ParamValue::string(optKey))) {
                                            executeCommand(std::move(cmd));
                                            executedBulkEdit = true;
                                        }
                                    }
                                    if (sel) ImGui::SetItemDefaultFocus();
                                    ImGui::PopID();
                                }
                            }
                            ImGui::EndCombo();
                        }
                        break;
                    }
                    case gamedata::ParameterType::ResourceChoice: {
                        std::string preview = "<Mixed>";
                        if (sp.is_uniform && sp.uniform_value.isString()) {
                            preview = getResourceDisplayName(gameData, sp.uniform_value.asString());
                        }
                        ImGui::TextUnformatted(fullLabel.c_str());
                        ImGui::SetNextItemWidth(-FLT_MIN);
                        if (ImGui::BeginCombo("##bulk_val", preview.c_str())) {
                            ImGuiListClipper clipper;
                            clipper.Begin(static_cast<int>(sp.allowed_resources.size()));
                            while (clipper.Step()) {
                                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                                    const std::string& resId = sp.allowed_resources[static_cast<size_t>(i)];
                                    const std::string resLbl = getResourceDisplayName(gameData, resId);
                                    const bool sel = sp.is_uniform && sp.uniform_value.isString() &&
                                                     sp.uniform_value.asString() == resId;
                                    ImGui::PushID(resId.c_str());
                                    if (const Resource* res = gameData.findResource(resId)) {
                                        ImGui::Image(
                                            IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                                            ImVec2(fontSize, fontSize));
                                        ImGui::SameLine();
                                    }
                                    if (ImGui::Selectable(resLbl.c_str(), sel)) {
                                        if (auto cmd = buildBulkChangeParamCommand(
                                                *m_graph, targetIds, pdef.id,
                                                gamedata::ParamValue::string(resId))) {
                                            executeCommand(std::move(cmd));
                                            executedBulkEdit = true;
                                        }
                                    }
                                    if (sel) ImGui::SetItemDefaultFocus();
                                    ImGui::PopID();
                                }
                            }
                            ImGui::EndCombo();
                        }
                        break;
                    }
                    case gamedata::ParameterType::Slots: {
                        if (sp.common_slot_count > 0) {
                            const gamedata::OptionSet* os = gameData.findOptionSet(pdef.option_set);
                            ImGui::TextUnformatted(fullLabel.c_str());
                            for (int s = 0; s < sp.common_slot_count && !executedBulkEdit; ++s) {
                                ImGui::PushID(s);
                                if (s > 0) ImGui::SameLine();
                                std::string btnLbl = "<Mixed>";
                                if (sp.slot_is_uniform[static_cast<size_t>(s)]) {
                                    const auto& valOpt = sp.slot_uniform_values[static_cast<size_t>(s)];
                                    btnLbl = valOpt.has_value()
                                        ? getOptionDisplayLabel(os, *valOpt)
                                        : "[Empty]";
                                }
                                btnLbl += "##bulk_slot";
                                if (ImGui::SmallButton(btnLbl.c_str())) {
                                    ImGui::OpenPopup("##bulk_slot_picker");
                                }
                                if (ImGui::BeginPopup("##bulk_slot_picker")) {
                                    if (pdef.allow_empty && ImGui::Selectable("[Empty]")) {
                                        if (auto cmd = buildBulkChangeSlotCommand(
                                                *m_graph, targetIds, pdef.id, static_cast<size_t>(s), std::nullopt)) {
                                            executeCommand(std::move(cmd));
                                            executedBulkEdit = true;
                                        }
                                    }
                                    for (const std::string& optKey : sp.allowed_options) {
                                        const std::string optLbl = getOptionDisplayLabel(os, optKey);
                                        if (ImGui::Selectable(optLbl.c_str())) {
                                            if (auto cmd = buildBulkChangeSlotCommand(
                                                    *m_graph, targetIds, pdef.id, static_cast<size_t>(s), optKey)) {
                                                executeCommand(std::move(cmd));
                                                executedBulkEdit = true;
                                            }
                                        }
                                    }
                                    ImGui::EndPopup();
                                }
                                ImGui::PopID();
                            }
                        }
                        break;
                    }
                }
                ImGui::PopID();
            }
        }
        ImGui::PopID();
    }

    ImGui::PopID();
}

void FactoryNodeEditor::drawInspectorPanel() {
    if (m_lastInspectedSelectionGen != m_selectionGen) {
        commitActiveParamEdit();
        m_paramMathSession.clear();
        m_inspectorMachineMathSession.clear();
        m_bulkParamMathSession.clear();
        m_lastInspectedSelectionGen = m_selectionGen;
    }

    pruneDeletedSelectionIds();

    if (m_selectedNodeIds.empty()) {
        const auto& gameData = m_graph->getGameData();
        const theme::ThemePalette& pal = theme::getActiveThemePalette();
        ImGui::TextWrapped("Select one or more nodes to inspect or bulk-edit.");
        ImGui::Spacing();
        ImGui::Separator();
        ImGui::Spacing();
        ImGui::TextDisabled("Active Project");
        if (ImGui::BeginTable("##inspector_summary", 2, ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Key", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableSetupColumn("Val", ImGuiTableColumnFlags_WidthFixed);
            auto rowText = [](const char* k, const std::string& v, bool math) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextDisabled("%s", k);
                ImGui::TableNextColumn();
                if (math) {
                    ScopedFont mf(FontRegistry::resolveMathFont());
                    ImGui::TextUnformatted(v.c_str());
                } else {
                    ImGui::TextUnformatted(v.c_str());
                }
            };
            std::string packDisp = gameData.game.name.empty() ? gameData.game.id : gameData.game.name;
            if (!gameData.game.data_version.empty()) {
                packDisp += " " + gameData.game.data_version;
            }
            rowText("Game Pack", packDisp, false);
            rowText("Nodes", std::to_string(m_graph->getNodes().size()), true);
            rowText("Connections", std::to_string(m_graph->getConnections().size()), true);
            char msBuf[32];
            std::snprintf(msBuf, sizeof(msBuf), "%.2f ms", m_debugInfo.lastTotalSolveDurationMs);
            rowText("Last Solve", msBuf, true);
            ImGui::EndTable();
        }
        const ProblemCounts counts = getProblemCounts();
        if (counts.total() > 0) {
            ImGui::Spacing();
            ImGui::TextColored(counts.errors > 0 ? pal.statusError : pal.statusWarning,
                               "%zu problem(s) in project", counts.total());
        }
    } else if (m_selectedNodeIds.size() == 1) {
        drawNodePropertiesSection(m_selectedNodeIds[0]);
    } else {
        drawMultiNodeInspectorSection();
    }
}

void FactoryNodeEditor::drawProjectGlobalsSection(
    const std::vector<std::string>* filterGlobalIds,
    bool showResetButton) {
    const auto& gameData = m_graph->getGameData();
    if (gameData.globals.empty()) {
        ImGui::TextDisabled("No project globals defined in this game pack.");
        return;
    }

    ImGui::PushID(filterGlobalIds != nullptr ? "##project_globals_group" : "##project_globals");

    struct GlobalEntry {
        const gamedata::ParameterDef* def;
        gamedata::EvaluatedParamUi ui;
    };

    std::vector<GlobalEntry> entries;
    {
        const auto& resolved = m_graph->getResolvedGlobals();
        auto considerGlobal = [&](const gamedata::ParameterDef& gdef) {
            gamedata::EvaluatedParamUi ui = resolveEffectiveGlobalUi(gameData, resolved, gdef);
            const auto stIt = resolved.status_by_global.find(gdef.id);
            const gamedata::EvalStatus status = (stIt != resolved.status_by_global.end())
                ? stIt->second
                : gamedata::EvalStatus::OK;
            const auto msgIt = resolved.messages_by_global.find(gdef.id);
            const bool hasMessages = (msgIt != resolved.messages_by_global.end() && !msgIt->second.empty());
            if (!ui.visible && status == gamedata::EvalStatus::OK && !hasMessages) {
                return;
            }
            entries.push_back(GlobalEntry{&gdef, std::move(ui)});
        };

        if (filterGlobalIds != nullptr) {
            for (const std::string& gid : *filterGlobalIds) {
                if (const gamedata::ParameterDef* gdef = gameData.findGlobal(gid)) {
                    considerGlobal(*gdef);
                }
            }
        } else {
            for (const auto& gdef : gameData.globals) {
                considerGlobal(gdef);
            }
        }
    }

    if (entries.empty()) {
        ImGui::TextDisabled("No visible project globals.");
    } else if (filterGlobalIds != nullptr) {
        // Explicit globals_group preserves pack-declared order directly without re-grouping
        for (const auto& entry : entries) {
            const gamedata::ParameterDef* gdef = entry.def;
            const auto& curResolved = m_graph->getResolvedGlobals();
            gamedata::EvaluatedParamUi curUi = resolveEffectiveGlobalUi(gameData, curResolved, *gdef);
            if (curUi.visible) {
                drawParameterWidget(/*isGlobal=*/true, 0, *gdef, curUi,
                                    /*inNodeBody=*/false, -FLT_MIN, nullptr);
            } else {
                const auto stIt = curResolved.status_by_global.find(gdef->id);
                const gamedata::EvalStatus st = (stIt != curResolved.status_by_global.end())
                    ? stIt->second
                    : gamedata::EvalStatus::OK;
                if (st != gamedata::EvalStatus::OK) {
                    const std::string& lbl = gdef->label.empty() ? gdef->id : gdef->label;
                    ImGui::TextColored(evalStatusColor(st), "%s [%s]",
                                       lbl.c_str(), evalStatusLabel(st));
                }
            }
            const auto& postResolved = m_graph->getResolvedGlobals();
            if (auto msgIt = postResolved.messages_by_global.find(gdef->id);
                msgIt != postResolved.messages_by_global.end()) {
                for (const auto& msg : msgIt->second) {
                    ImGui::PushTextWrapPos(0.0f);
                    ImGui::TextColored(evalStatusColor(msg.severity), "%s: %s",
                                       evalStatusLabel(msg.severity), msg.text.c_str());
                    ImGui::PopTextWrapPos();
                }
            }
        }
    } else {
        // Group globals by ui.group in first-appearance order (matching drawNodeParameters)
        std::vector<std::string> groupOrder;
        std::unordered_map<std::string, std::vector<size_t>> groupedIndices;
        for (size_t i = 0; i < entries.size(); ++i) {
            const std::string& grp = entries[i].def->ui.group;
            if (!groupedIndices.contains(grp)) {
                groupOrder.push_back(grp);
            }
            groupedIndices[grp].push_back(i);
        }

        for (size_t gi = 0; gi < groupOrder.size(); ++gi) {
            const std::string& grp = groupOrder[gi];
            if (!grp.empty()) {
                if (gi > 0) {
                    ImGui::Spacing();
                }
                ImGui::TextDisabled("%s", grp.c_str());
                ImGui::Separator();
            }
            for (size_t idx : groupedIndices[grp]) {
                const gamedata::ParameterDef* gdef = entries[idx].def;
                const auto& curResolved = m_graph->getResolvedGlobals();
                gamedata::EvaluatedParamUi curUi = resolveEffectiveGlobalUi(gameData, curResolved, *gdef);

                if (curUi.visible) {
                    drawParameterWidget(/*isGlobal=*/true, 0, *gdef, curUi,
                                        /*inNodeBody=*/false, -FLT_MIN, nullptr);
                } else {
                    const auto stIt = curResolved.status_by_global.find(gdef->id);
                    const gamedata::EvalStatus st = (stIt != curResolved.status_by_global.end())
                        ? stIt->second
                        : gamedata::EvalStatus::OK;
                    if (st != gamedata::EvalStatus::OK) {
                        const std::string& lbl = gdef->label.empty() ? gdef->id : gdef->label;
                        ImGui::TextColored(evalStatusColor(st), "%s [%s]",
                                           lbl.c_str(), evalStatusLabel(st));
                    }
                }

                const auto& postResolved = m_graph->getResolvedGlobals();
                if (auto msgIt = postResolved.messages_by_global.find(gdef->id);
                    msgIt != postResolved.messages_by_global.end()) {
                    for (const auto& msg : msgIt->second) {
                        ImGui::PushTextWrapPos(0.0f);
                        ImGui::TextColored(evalStatusColor(msg.severity), "%s: %s",
                                           evalStatusLabel(msg.severity), msg.text.c_str());
                        ImGui::PopTextWrapPos();
                    }
                }
            }
        }
    }

    if (showResetButton) {
        ImGui::Spacing();
        ImGui::BeginDisabled(m_graph->getGlobals().empty() && m_graph->getGlobalExprs().empty());
        if (ImGui::SmallButton("Reset to Defaults##reset_globals")) {
            resetProjectGlobals();
        }
        ImGui::EndDisabled();
    }

    ImGui::PopID();
}

void FactoryNodeEditor::drawGlobalsPanel() {
    drawProjectGlobalsSection(nullptr, /*showResetButton=*/true);
}

void FactoryNodeEditor::drawProblemsPanel(bool* requestFocusGlobalsOut) {
    ensureProblemsCacheFresh();
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const ProblemCounts& counts = m_cachedProblemCounts;

    // Filter pills bar
    auto filterPill = [&](const char* label, size_t count, ProblemFilter filter, const ImVec4& accent) {
        const bool active = (m_problemFilter == filter);
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%s (%zu)##pf_%s", label, count, label);
        if (active) {
            ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(accent.x, accent.y, accent.z, 0.28f));
            ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(accent.x, accent.y, accent.z, 0.40f));
        }
        if (ImGui::SmallButton(buf)) {
            m_problemFilter = filter;
        }
        if (active) {
            ImGui::PopStyleColor(2);
        }
    };

    filterPill("All", counts.total(), ProblemFilter::All, pal.accent);
    ImGui::SameLine();
    filterPill("Errors", counts.errors, ProblemFilter::Errors, pal.statusError);
    ImGui::SameLine();
    filterPill("Warnings", counts.warnings, ProblemFilter::Warnings, pal.statusWarning);
    ImGui::SameLine();
    filterPill("Bottlenecks", counts.bottlenecks, ProblemFilter::Bottlenecks, pal.statusBottleneck);

    // Inline text filter
    ImGui::SameLine();
    const float clearBtnSize = ImGui::GetFrameHeight();
    const float searchW = std::max(100.0f, ImGui::GetContentRegionAvail().x -
                                           (m_problemSearchBuf[0] != '\0' ? clearBtnSize + 4.0f : 0.0f));
    ImGui::SetNextItemWidth(searchW);
    ImGui::InputTextWithHint("##problems_filter", "Filter problems...",
                             m_problemSearchBuf, sizeof(m_problemSearchBuf));
    if (m_problemSearchBuf[0] != '\0') {
        ImGui::SameLine(0.0f, 4.0f);
        if (ui_icons::closeIconButton("##clear_problems_filter", clearBtnSize,
                                      ImGui::GetColorU32(pal.textMuted))) {
            m_problemSearchBuf[0] = '\0';
        }
    }

    ImGui::Separator();

    const std::string queryLower = toLowerAsciiLocal(m_problemSearchBuf);
    std::vector<size_t> visibleIndices;
    visibleIndices.reserve(m_cachedProblems.size());
    for (size_t i = 0; i < m_cachedProblems.size(); ++i) {
        const GraphProblem& p = m_cachedProblems[i];
        if (m_problemFilter == ProblemFilter::Errors && p.severity != ProblemSeverity::Error) continue;
        if (m_problemFilter == ProblemFilter::Warnings && p.severity != ProblemSeverity::Warning) continue;
        if (m_problemFilter == ProblemFilter::Bottlenecks && p.severity != ProblemSeverity::Bottleneck) continue;
        if (!queryLower.empty()) {
            const std::string hay = toLowerAsciiLocal(p.tag + " " + p.subject + " " + p.message);
            if (hay.find(queryLower) == std::string::npos) continue;
        }
        visibleIndices.push_back(i);
    }

    if (visibleIndices.empty()) {
        if (m_cachedProblems.empty()) {
            ImGui::TextDisabled("No problems detected in active project.");
        } else {
            ImGui::TextDisabled("No problems match the current filter.");
        }
        return;
    }

    const ImGuiTableFlags tableFlags = ImGuiTableFlags_Resizable | ImGuiTableFlags_RowBg |
                                       ImGuiTableFlags_ScrollY | ImGuiTableFlags_SizingStretchProp;
    if (ImGui::BeginTable("##problems_table", 3, tableFlags)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("Severity", ImGuiTableColumnFlags_WidthFixed, 130.0f);
        ImGui::TableSetupColumn("Target", ImGuiTableColumnFlags_WidthStretch, 0.30f);
        ImGui::TableSetupColumn("Description", ImGuiTableColumnFlags_WidthStretch, 0.70f);
        ImGui::TableHeadersRow();

        ImGuiListClipper clipper;
        clipper.Begin(static_cast<int>(visibleIndices.size()));
        while (clipper.Step()) {
            for (int row = clipper.DisplayStart; row < clipper.DisplayEnd; ++row) {
                const GraphProblem& p = m_cachedProblems[visibleIndices[static_cast<size_t>(row)]];
                ImGui::PushID(row);
                ImGui::TableNextRow();
                ImGui::TableNextColumn();

                const ImVec4 sevCol = (p.severity == ProblemSeverity::Error)
                    ? pal.statusError
                    : (p.severity == ProblemSeverity::Bottleneck ? pal.statusBottleneck : pal.statusWarning);
                const float iconSize = std::max(12.0f, ImGui::GetFontSize() * 0.85f);
                const ImVec2 rowStart = ImGui::GetCursorScreenPos();
                const float rowH = ImGui::GetTextLineHeightWithSpacing();

                const bool clicked = ImGui::Selectable("##prob_row", false,
                                                       ImGuiSelectableFlags_SpanAllColumns |
                                                       ImGuiSelectableFlags_AllowDoubleClick,
                                                       ImVec2(0.0f, rowH));
                const bool doubleClicked = clicked && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
                if (clicked) {
                    if (p.target_kind == ProblemTargetKind::ProjectGlobal) {
                        if (requestFocusGlobalsOut) {
                            *requestFocusGlobalsOut = true;
                        }
                    } else if (p.target_kind == ProblemTargetKind::Connection &&
                               p.connection_id != static_cast<uint64_t>(-1)) {
                        focusConnection(p.connection_id);
                    } else if (p.node_id != static_cast<uint64_t>(-1)) {
                        focusNode(p.node_id, /*zoomToFit=*/doubleClicked);
                    }
                }

                ImDrawList* dl = ImGui::GetWindowDrawList();
                const ImVec2 iconCenter(rowStart.x + iconSize * 0.5f + 2.0f,
                                        rowStart.y + rowH * 0.5f);
                if (p.severity == ProblemSeverity::Error) {
                    ui_icons::drawErrorCircle(dl, iconCenter, iconSize, ImGui::GetColorU32(sevCol));
                } else if (p.severity == ProblemSeverity::Bottleneck) {
                    ui_icons::drawBottleneckGlyph(dl, iconCenter, iconSize, ImGui::GetColorU32(sevCol));
                } else {
                    ui_icons::drawWarningTriangle(dl, iconCenter, iconSize, ImGui::GetColorU32(sevCol));
                }

                ImGui::SetCursorScreenPos(ImVec2(rowStart.x + iconSize + 8.0f,
                                                 rowStart.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f));
                ImGui::TextColored(sevCol, "%s", p.tag.c_str());

                ImGui::TableNextColumn();
                ImGui::TextUnformatted(p.subject.c_str());

                ImGui::TableNextColumn();
                ImGui::TextUnformatted(p.message.c_str());

                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
}

void FactoryNodeEditor::drawGraphExplorerPanel(bool focusSearch) {
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const auto& gameData = m_graph->getGameData();

    // Search input row with vector magnifier + clear button
    const float frameH = ImGui::GetFrameHeight();
    const float iconPad = frameH;
    const ImVec2 searchStartPos = ImGui::GetCursorScreenPos();
    const float clearBtnW = (m_explorerSearchBuf[0] != '\0') ? (frameH + 4.0f) : 0.0f;
    const float inputW = std::max(80.0f, ImGui::GetContentRegionAvail().x - iconPad - clearBtnW);

    ImGui::Dummy(ImVec2(iconPad, frameH));
    ui_icons::drawSearchMagnifier(
        ImGui::GetWindowDrawList(),
        ImVec2(searchStartPos.x + iconPad * 0.5f, searchStartPos.y + frameH * 0.5f),
        std::max(12.0f, ImGui::GetFontSize() * 0.85f),
        ImGui::GetColorU32(pal.textMuted));

    ImGui::SameLine(0.0f, 0.0f);
    if (focusSearch) {
        ImGui::SetKeyboardFocusHere();
    }
    ImGui::SetNextItemWidth(inputW);
    const bool enterPressed = ImGui::InputTextWithHint(
        "##explorer_search",
        "Search nodes, machines, resources...",
        m_explorerSearchBuf,
        sizeof(m_explorerSearchBuf),
        ImGuiInputTextFlags_EnterReturnsTrue);

    if (m_explorerSearchBuf[0] != '\0') {
        ImGui::SameLine(0.0f, 4.0f);
        if (ui_icons::closeIconButton("##clear_explorer_search", frameH,
                                      ImGui::GetColorU32(pal.textMuted))) {
            m_explorerSearchBuf[0] = '\0';
        }
    }

    ensureExplorerCacheFresh();

    if (enterPressed && !m_cachedExplorerRows.empty()) {
        focusNode(m_cachedExplorerRows.front().node_id, /*zoomToFit=*/false);
    }

    ImGui::Separator();

    // Subgraph-ready collapsible tree container (`Root (N)`)
    char rootLabel[64];
    std::snprintf(rootLabel, sizeof(rootLabel), "Root (%zu)###explorer_root", m_cachedExplorerRows.size());
    if (ImGui::TreeNodeEx(rootLabel, ImGuiTreeNodeFlags_DefaultOpen | ImGuiTreeNodeFlags_SpanAvailWidth)) {
        if (m_cachedExplorerRows.empty()) {
            ImGui::TextDisabled(m_graph->getNodes().empty()
                ? "Graph is empty."
                : "No nodes match search.");
        } else {
            ImGui::BeginChild("##explorer_rows", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None);

            std::unordered_set<uint64_t> selectedSet(m_selectedNodeIds.begin(), m_selectedNodeIds.end());
            const float fontSize = ImGui::GetFontSize();
            const float rowH = std::max(22.0f, fontSize + 6.0f);
            const float iconSize = std::max(14.0f, fontSize * 0.95f);

            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(m_cachedExplorerRows.size()), rowH);
            while (clipper.Step()) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    const ExplorerNodeEntry& entry = m_cachedExplorerRows[static_cast<size_t>(i)];
                    const bool isSel = selectedSet.contains(entry.node_id);

                    ImGui::PushID(static_cast<int>(entry.node_id));
                    const ImVec2 rowMin = ImGui::GetCursorScreenPos();
                    const float availW = ImGui::GetContentRegionAvail().x;

                    const bool clicked = ImGui::Selectable("##exp_row", isSel,
                                                           ImGuiSelectableFlags_AllowDoubleClick,
                                                           ImVec2(availW, rowH));
                    const bool doubleClicked = clicked && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
                    if (clicked) {
                        if (ImGui::GetIO().KeyShift) {
                            selectNodes({entry.node_id}, /*append=*/true);
                        } else {
                            focusNode(entry.node_id, /*zoomToFit=*/doubleClicked);
                        }
                    }

                    if (ImGui::IsItemHovered() && !entry.machine_name.empty()) {
                        ImGui::SetTooltip("%s (%s)", entry.display_name.c_str(), entry.machine_name.c_str());
                    }

                    ImDrawList* dl = ImGui::GetWindowDrawList();
                    float xCursor = rowMin.x + 4.0f;

                    // Dynamic machine icon
                    if (const Machine* mach = gameData.findMachine(entry.machine_key)) {
                        ImTextureID icon = entry.variant_icon_id.empty()
                            ? IconCache::instance().getMachineIcon(m_iconPackageId, *mach)
                            : IconCache::instance().getMachineIcon(m_iconPackageId, *mach, entry.variant_icon_id);
                        const float iconY = rowMin.y + (rowH - iconSize) * 0.5f;
                        dl->AddImage(icon, ImVec2(xCursor, iconY), ImVec2(xCursor + iconSize, iconY + iconSize));
                        xCursor += iconSize + 6.0f;
                    }

                    // Right-aligned status dot + tabular machine count
                    const float dotRadius = 3.5f;
                    const float dotCenterX = rowMin.x + availW - dotRadius - 6.0f;
                    const float midY = rowMin.y + rowH * 0.5f;
                    ImVec4 dotCol = pal.statusOk;
                    switch (entry.health) {
                        case ExplorerNodeHealth::Ok:         dotCol = pal.statusOk; break;
                        case ExplorerNodeHealth::Warning:    dotCol = pal.statusWarning; break;
                        case ExplorerNodeHealth::Bottleneck: dotCol = pal.statusBottleneck; break;
                        case ExplorerNodeHealth::Error:      dotCol = pal.statusError; break;
                        case ExplorerNodeHealth::Muted:      dotCol = pal.statusMuted; break;
                    }
                    ui_icons::drawStatusDot(dl, ImVec2(dotCenterX, midY), dotRadius, ImGui::GetColorU32(dotCol));

                    const std::string countText = entry.muted
                        ? "muted"
                        : numfmt::formatNumber(entry.machine_count, m_graph->getDisplayPrecision());
                    ImFont* mathFont = FontRegistry::resolveMathFont();
                    const ImVec2 countSz = mathFont
                        ? mathFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, countText.c_str())
                        : ImGui::CalcTextSize(countText.c_str());
                    const float countX = dotCenterX - dotRadius - 8.0f - countSz.x;
                    if (countX > xCursor + 24.0f) {
                        dl->AddText(mathFont, fontSize,
                                    ImVec2(countX, rowMin.y + (rowH - countSz.y) * 0.5f),
                                    ImGui::GetColorU32(entry.muted ? pal.textMuted : pal.textPrimary),
                                    countText.c_str());
                    }

                    // Truncated node display name
                    const float maxNameW = std::max(16.0f, countX - xCursor - 8.0f);
                    const std::string dispName = truncateTextToWidth(entry.display_name, maxNameW);
                    dl->AddText(ImVec2(xCursor, rowMin.y + (rowH - ImGui::GetTextLineHeight()) * 0.5f),
                                ImGui::GetColorU32(entry.muted ? pal.textMuted : pal.textPrimary),
                                dispName.c_str());

                    ImGui::PopID();
                }
            }
            ImGui::EndChild();
        }
        ImGui::TreePop();
    }
}




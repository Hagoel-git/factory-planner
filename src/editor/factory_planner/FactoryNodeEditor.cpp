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

bool nodeSideHasConstraintGlyph(const FactoryGraph& graph, const Node& node, bool isInput) {
    const auto& portIds = isInput ? node.input_ports : node.output_ports;
    for (uint64_t pid : portIds) {
        const Port* p = graph.getPort(pid);
        if (!p || !p->active) continue;
        if (!p->constraint_expr_error.empty() ||
            p->user_constraint >= 0.0 ||
            p->constraint_mode == ConstraintMode::PUSH) {
            return true;
        }
    }
    return false;
}

bool subgraphSideHasConstraintGlyph(const SubgraphCardView& card, bool isInput) {
    const auto& pins = isInput ? card.input_pins : card.output_pins;
    for (const auto& pin : pins) {
        if (pin.has_formula_error || pin.has_constraint) {
            return true;
        }
    }
    return false;
}

CrossingWaypointData insertCrossingWaypointData(
    const std::optional<CrossingWaypointData>& base,
    size_t index,
    const Vec2& pos,
    bool asLabelWaypoint) {
    CrossingWaypointData out = base.value_or(CrossingWaypointData{});
    const size_t clamped = std::min(index, out.waypoints.size());
    out.waypoints.insert(out.waypoints.begin() + static_cast<std::ptrdiff_t>(clamped), pos);
    if (asLabelWaypoint) {
        out.label_waypoint_index = clamped;
    } else if (out.label_waypoint_index.has_value() && clamped <= *out.label_waypoint_index) {
        ++(*out.label_waypoint_index);
    }
    return out;
}

std::optional<CrossingWaypointData> moveCrossingWaypointData(
    const std::optional<CrossingWaypointData>& base,
    size_t index,
    const Vec2& pos) {
    if (!base.has_value() || index >= base->waypoints.size() || !pos.isFinite()) {
        return std::nullopt;
    }
    CrossingWaypointData out = *base;
    out.waypoints[index] = pos;
    return out;
}

std::optional<CrossingWaypointData> removeCrossingWaypointData(
    const std::optional<CrossingWaypointData>& base,
    size_t index) {
    if (!base.has_value() || index >= base->waypoints.size()) {
        return std::nullopt;
    }
    CrossingWaypointData out = *base;
    out.waypoints.erase(out.waypoints.begin() + static_cast<std::ptrdiff_t>(index));
    if (out.label_waypoint_index.has_value()) {
        if (*out.label_waypoint_index == index) {
            out.label_waypoint_index.reset();
        } else if (index < *out.label_waypoint_index) {
            --(*out.label_waypoint_index);
        }
    }
    if (out.waypoints.empty()) {
        return std::nullopt;
    }
    return out;
}

const char* subgraphHealthLabel(SubgraphHealth health) {
    switch (health) {
        case SubgraphHealth::Ok:         return "OK";
        case SubgraphHealth::Muted:      return "Muted";
        case SubgraphHealth::Warning:    return "Warning";
        case SubgraphHealth::Bottleneck: return "Bottleneck";
        case SubgraphHealth::Error:      return "Error";
    }
    return "OK";
}

ImVec4 subgraphHealthColor(const theme::ThemePalette& pal, SubgraphHealth health) {
    switch (health) {
        case SubgraphHealth::Ok:         return pal.statusOk;
        case SubgraphHealth::Muted:      return pal.statusMuted;
        case SubgraphHealth::Warning:    return pal.statusWarning;
        case SubgraphHealth::Bottleneck: return pal.statusBottleneck;
        case SubgraphHealth::Error:      return pal.statusError;
    }
    return pal.statusOk;
}

std::string formatFullSubgraphBreadcrumbPath(
    const FactoryGraph& graph,
    uint64_t subgraphId,
    std::string_view leafName = {}) {
    std::string path = "Root";
    const std::vector<uint64_t> chain = graph.getSubgraphPath(subgraphId);
    for (uint64_t id : chain) {
        if (id == kRootSubgraphId) continue;
        if (const Subgraph* sg = graph.getSubgraph(id)) {
            path += " > ";
            path += sg->name.empty() ? ("Subgraph " + std::to_string(sg->id)) : sg->name;
        }
    }
    if (!leafName.empty()) {
        path += " > ";
        path.append(leafName.data(), leafName.size());
    }
    return path;
}

ImVec2 resolveNodeSizeForBounds(const Node& node, const FactoryGraph& graph) {
    if (std::isfinite(node.size.x) && std::isfinite(node.size.y) &&
        node.size.x > 0.0f && node.size.y > 0.0f &&
        node.size.x <= kMaxNodeDimension && node.size.y <= kMaxNodeDimension) {
        return ImVec2(node.size.x, node.size.y);
    }
    const NodeLayout layout = computeNodeLayout(
        node, graph.getGameData(), SettingsManager::instance().getSettings().nodeDensity,
        graph.getNodeEval(node.id), nullptr,
        nodeSideHasConstraintGlyph(graph, node, true),
        nodeSideHasConstraintGlyph(graph, node, false));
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
    if (m_isFocused) {
        handleUserInteractions();
    }
    handleContextMenus();
    handlePopups();

    syncSelectionCache();
    {
        float zoom = ed::GetCurrentZoom();
        if (std::isfinite(zoom) && zoom > 0.0f) {
            m_lastZoom = zoom;
        }
    }

    ed::End(); // End node editor
    m_inEditorBeginEnd = false;
    m_hasRenderedOnce = true;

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
            NotificationManager::instance().addNotification(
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
            NotificationManager::instance().addNotification(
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
    m_quadtreeNeedsRebuild = true;
    m_staggerDirty = true;
    m_connectionBoundsDirty = true;
    m_problemsCacheTopologyGen = 0;
    m_problemsCacheSolveGen = 0;
    m_explorerCacheTopologyGen = 0;
    m_explorerCacheSolveGen = 0;
    m_sharedCacheTopologyGen = 0;
    m_sharedCacheSolveGen = 0;
    m_subgraphInnerBulkTopoGen = 0;
    m_subgraphInnerBulkSolveGen = 0;
    m_totalsCache.valid = false;
    m_groupTooltipCache.valid = false;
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
            NotificationManager::instance().addNotification("Paste Failed", "All " + std::to_string(skippedNodes) + " copied nodes contained invalid recipes/machines for this game version.", NotificationType::Warning);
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
        NotificationManager::instance().addNotification("Partial Paste", std::to_string(skippedNodes) + " node(s) were skipped because their recipes or machines don't exist in this game data.", NotificationType::Warning);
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
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const NodeDensity density = SettingsManager::instance().getSettings().nodeDensity;
    if (density != m_lastRenderedDensity) {
        m_lastRenderedDensity = density;
        m_quadtreeNeedsRebuild = true;
    }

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
    outsidePills.reserve(32);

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

        // Precompute EvaluatedNodeView once for non-Minimal recipe cards (D-UI-14)
        gamedata::EvaluatedNodeView nodeView;
        bool hasNodeView = false;
        if (!node->isVirtualTerminal() && !node->is_unresolved &&
            density != NodeDensity::Minimal && nodeEval != nullptr) {
            const double solvedCraftsPerSec = (nodeEval->craft_time_s > 1e-9)
                ? (node->machine_count / nodeEval->craft_time_s)
                : 0.0;
            nodeView = gamedata::evaluateNodeView(
                gameDataRef, node->machine_key, node->selected_recipe_key,
                *nodeEval, nodeMetrics, node->machine_count, solvedCraftsPerSec,
                m_graph->getResolvedGlobals());
            hasNodeView = true;
        }

        const bool hasInputGlyph = nodeSideHasConstraintGlyph(*m_graph, *node, true);
        const bool hasOutputGlyph = nodeSideHasConstraintGlyph(*m_graph, *node, false);

        const NodeLayout layout = computeNodeLayout(
            *node, gameDataRef, density, nodeEval, hasNodeView ? &nodeView : nullptr,
            hasInputGlyph, hasOutputGlyph);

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

        auto drawPinRow = [&](const Port& port, const Rect& rowRect, bool isInput, bool showLabel) {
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

            const bool sideHasGlyph = isInput ? hasInputGlyph : hasOutputGlyph;
            const PinRowGeometry g = computePinRowGeometry(rowRect, isInput, layout.size.x, showLabel, sideHasGlyph);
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
            if (vis.show_outside_label) {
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
            if (layout.isTerminalSource && !node->output_ports.empty() && !layout.outputPinRects.empty()) {
                singlePort = m_graph->getPort(node->output_ports.front());
                if (singlePort) {
                    drawPinRow(*singlePort, layout.outputPinRects.front(), /*isInput=*/false, /*showLabel=*/false);
                }
            } else if (!layout.isTerminalSource && !node->input_ports.empty() && !layout.inputPinRects.empty()) {
                singlePort = m_graph->getPort(node->input_ports.front());
                if (singlePort) {
                    drawPinRow(*singlePort, layout.inputPinRects.front(), /*isInput=*/true, /*showLabel=*/false);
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
            size_t inIdx = 0;
            for (uint64_t pid : node->input_ports) {
                const Port* p = m_graph->getPort(pid);
                if (!p || !p->active || p->resource_key.empty() || !gameDataRef.findResource(p->resource_key)) {
                    continue;
                }
                if (inIdx >= layout.inputPinRects.size()) break;
                drawPinRow(*p, layout.inputPinRects[inIdx++], /*isInput=*/true, layout.showResourceNames);
            }

            // 3. Right (Output) Pin Column
            size_t outIdx = 0;
            for (uint64_t pid : node->output_ports) {
                const Port* p = m_graph->getPort(pid);
                if (!p || !p->active || p->resource_key.empty() || !gameDataRef.findResource(p->resource_key)) {
                    continue;
                }
                if (outIdx >= layout.outputPinRects.size()) break;
                drawPinRow(*p, layout.outputPinRects[outIdx++], /*isInput=*/false, layout.showResourceNames);
            }

            // 4. Middle Column: Dynamic Machine Icon + Corner icon_badge
            const Machine* machPtr = gameDataRef.findMachine(node->machine_key);
            const ImVec2 machMin(nodeOrigin.x + layout.machineIconRect.min.x, nodeOrigin.y + layout.machineIconRect.min.y);
            const ImVec2 machMax(nodeOrigin.x + layout.machineIconRect.max.x, nodeOrigin.y + layout.machineIconRect.max.y);
            if (dl) {
                if (machPtr) {
                    gamedata::ResolvedNodeIcon resolvedIcon;
                    if (nodeEval != nullptr) {
                        resolvedIcon = gamedata::resolveNodeIcon(
                            gameDataRef, node->machine_key, *nodeEval,
                            node->selected_recipe_key, &m_graph->getResolvedGlobals());
                    }
                    const ImTextureID machTex = resolvedIcon.icon_id.empty()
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
                            dl->AddRectFilled(bMin - ImVec2(1, 1), bMax + ImVec2(1, 1), cardFillOpaqueU32, 2.5f);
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
                char nidBuf[32];
                snprintf(nidBuf, sizeof(nidBuf), "##nbody_%" PRIu64, node->id);
                ImGui::PushID(nidBuf);
                ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(3.0f, 1.0f));
                ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(3.0f, 0.0f));
                if (nodeBaseAlpha < 0.999f) {
                    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, ImGui::GetStyle().Alpha * nodeBaseAlpha);
                }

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
                            if (const auto* pdef = gameDataRef.findParameter(row.id)) {
                                const auto pui = resolveEffectiveParamUi(gameDataRef, nodeEval, *pdef);
                                if (pui.visible) {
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

                if (nodeBaseAlpha < 0.999f) {
                    ImGui::PopStyleVar();
                }
                ImGui::PopStyleVar(2);
                ImGui::PopID();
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

    // Current view scale for zoom-adaptive card LOD (Subgraphs spec §4.2: <0.15 silhouette, <0.45 hide pills)
    const float canvasInvZoom = ed::GetCurrentZoom();
    const float canvasViewScale = (std::isfinite(canvasInvZoom) && canvasInvZoom > 1e-6f)
        ? (1.0f / canvasInvZoom)
        : 1.0f;
    const bool useSimplifiedCardLod = (canvasViewScale < 0.15f);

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
                if (vis.show_outside_label) {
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
            // Simplified silhouette LOD (< 0.15 zoom, §4.2): accent fill + icon + name/count + border
            const ImVec2 cMin = cardOrigin;
            const ImVec2 cMax(cardOrigin.x + layout.size.x, cardOrigin.y + layout.size.y);
            dl->AddRectFilled(cMin, cMax, toU32Alpha(accentCol, 0.24f * cardBaseAlpha), 5.0f);
            dl->AddRect(cMin, cMax, toU32Alpha(accentCol, 0.90f * cardBaseAlpha), 5.0f, 0, 2.0f);
            const float iconSz = std::clamp(std::min(layout.size.x, layout.size.y) * 0.42f, 20.0f, 44.0f);
            const ImVec2 iMin(cMin.x + (layout.size.x - iconSz) * 0.5f, cMin.y + 8.0f);
            const ImVec2 iMax(iMin.x + iconSz, iMin.y + iconSz);
            drawResolvedSubgraphIcon(iMin, iMax, cardBaseAlpha);
            const std::string silLabel = truncateForFont(uiFont, kCanvasUiFontSize, sg->name, layout.size.x - 10.0f);
            const ImVec2 lSz = calcTextSize(uiFont, kCanvasUiFontSize, silLabel);
            dl->AddText(uiFont, kCanvasUiFontSize,
                        ImVec2(cMin.x + (layout.size.x - lSz.x) * 0.5f, std::min(cMax.y - lSz.y - 4.0f, iMax.y + 4.0f)),
                        toU32Alpha(pal.textPrimary, cardBaseAlpha), silLabel.c_str());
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

            if (dl) {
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
        // ed::GetCurrentZoom() returns InvScale (1.0f / ViewScale); invert to get actual zoom factor.
        const float rawInvZoom = ed::GetCurrentZoom();
        const float viewScale = (std::isfinite(rawInvZoom) && rawInvZoom > 1e-6f) ? (1.0f / rawInvZoom) : 1.0f;

        // 1. Floating outside pin labels (auto-hidden when zoomed out below 45% per REV-5)
        if (viewScale >= 0.45f) {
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
    ensureConnectionStaggerFresh();

    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    auto& edStyle = ed::GetStyle();
    edStyle.LinkLabelFont = FontRegistry::resolveMathFont();
    edStyle.LinkLabelFontSize = std::max(10.0f, ImGui::GetFontSize() * 0.80f);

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

    if (m_recipePickerReplaceNodeId.has_value()) {
        const uint64_t targetNodeId = *m_recipePickerReplaceNodeId;
        m_recipePickerReplaceNodeId.reset();
        if (const Node* targetNode = m_graph->getNode(targetNodeId); targetNode && !targetNode->isVirtualTerminal()) {
            const std::string oldRecipeKey = targetNode->selected_recipe_key;
            const std::string selectedMachineId = resolveSelectedPickerMachineId(recipe);
            auto cmd = std::make_unique<ChangeRecipeCommand>(
                targetNodeId, oldRecipeKey, recipe.id, selectedMachineId);
            const ChangeRecipeCommand* cmdPtr = cmd.get();
            executeCommand(std::move(cmd));
            if (cmdPtr && cmdPtr->getLastResult().ok && cmdPtr->getLastResult().dropped_connections > 0) {
                const auto& rr = cmdPtr->getLastResult();
                NotificationManager::instance().addNotification(
                    "Recipe Replaced",
                    "Kept " + std::to_string(rr.preserved_connections) + " wire(s), removed " +
                        std::to_string(rr.dropped_connections) + " incompatible wire(s).",
                    NotificationType::Info,
                    4.0f);
            }
        }
        ImGui::CloseCurrentPopup();
        return;
    }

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
                if (SettingsManager::instance().getSettings().nodeDensity == NodeDensity::Detailed) {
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
        } else {
            // Matching port comes from a profile extra_port (e.g. xout:power_out / xin:power_in).
            const float node_h = std::max(48.0f, std::max(in_h, out_h));
            nodePos.y -= pad_y + node_h * 0.5f;
            if (!is_target_input) {
                const float node_w = pad_x + in_w + space_x + 48.0f + space_x + out_w + pad_x;
                nodePos.x -= node_w;
            }
        }
    }

    std::string selectedMachineId = resolveSelectedPickerMachineId(recipe);
    if (selectedMachineId.empty() && hasActiveContext && !portResourceKey.empty()) {
        if (auto rit = gameData.recipe_index.find(recipe.id); rit != gameData.recipe_index.end()) {
            const gamedata::RecipeSearchContextKind ctxKind = portIsInput
                ? gamedata::RecipeSearchContextKind::ProducingResource
                : gamedata::RecipeSearchContextKind::ConsumingResource;
            selectedMachineId = m_recipeSearchState.findCompatibleMachineForContext(
                gameData,
                recipeSearchIndex(),
                static_cast<uint32_t>(rit->second),
                ctxKind,
                portResourceKey,
                &m_graph->getResolvedGlobals(),
                m_graph->getGlobalsRevision(),
                &m_graph->getEntityVisibility());
        }
    }
    const std::optional<ProxyPinHandleKey> proxyCtx =
        hasActiveContext ? m_recipePickerProxyContext : std::nullopt;
    m_selectedPortId = static_cast<uint64_t>(-1);
    m_recipePickerProxyContext.reset();

    if (proxyCtx.has_value()) {
        // Check if dragging from a single-stub proxy pin -> create node & replace stub atomically!
        ensureCanvasViewFresh();
        std::optional<uint64_t> singleStubId;
        if (const SubgraphCardView* card = findCachedSubgraphCardView(proxyCtx->subgraph_id)) {
            const auto& pins = proxyCtx->is_output ? card->output_pins : card->input_pins;
            for (const ProxyPinView& pin : pins) {
                if (pin.resource_key == proxyCtx->resource_key) {
                    if (!pin.has_crossing_wires && !pin.has_unwired_ports &&
                        pin.has_stub_terminals && pin.stub_terminal_ids.size() == 1) {
                        singleStubId = pin.stub_terminal_ids[0];
                    }
                    break;
                }
            }
        }
        if (singleStubId.has_value()) {
            std::vector<uint64_t> peers;
            if (const Node* stubN = m_graph->getNode(*singleStubId); stubN && stubN->isVirtualTerminal()) {
                const bool isSource = (stubN->kind == NodeKind::ResourceSource);
                const auto& pids = isSource ? stubN->output_ports : stubN->input_ports;
                if (!pids.empty()) {
                    for (const Connection* c : m_graph->getConnectionsForPort(pids.front())) {
                        if (!c || c->state == WireState::INVALID) continue;
                        peers.push_back(isSource ? c->to_port : c->from_port);
                    }
                    std::sort(peers.begin(), peers.end());
                    peers.erase(std::unique(peers.begin(), peers.end()), peers.end());
                }
            }
            auto cmd = std::make_unique<CompositeCommand>("Add Node & Replace Stub", CommandFlags{true, true});
            cmd->addCommand(std::make_unique<RemoveNodeCommand>(*singleStubId));
            const uint64_t primary = peers.empty() ? static_cast<uint64_t>(-1) : peers.front();
            std::vector<uint64_t> extra;
            if (peers.size() > 1) {
                extra.assign(peers.begin() + 1, peers.end());
            }
            cmd->addCommand(std::make_unique<AddNodeCommand>(
                recipe.name, recipe.id, primary, Vec2{nodePos.x, nodePos.y},
                selectedMachineId, m_activeSubgraphId, std::move(extra)));
            executeCommand(std::move(cmd));
            ImGui::CloseCurrentPopup();
            return;
        }

        const auto innerCands = collectCompatibleInnerPorts(
            *m_graph, proxyCtx->subgraph_id, proxyCtx->resource_key, /*wantInput=*/!proxyCtx->is_output);
        if (innerCands.size() == 1 && !innerCands[0].is_virtual_stub) {
            executeCommand(std::make_unique<AddNodeCommand>(
                recipe.name, recipe.id, innerCands[0].port_id,
                Vec2{nodePos.x, nodePos.y}, selectedMachineId, m_activeSubgraphId));
        } else if (innerCands.size() >= 1) {
            SubgraphPortChooserState st;
            st.mode = PortChooserMode::CreateRecipeNode;
            st.anchorScreenPos = m_storedPopupPosition;
            st.targetSubgraphId = proxyCtx->subgraph_id;
            st.resourceKey = proxyCtx->resource_key;
            st.wantInput = !proxyCtx->is_output;
            st.pendingNodeCanvasPos = Vec2{nodePos.x, nodePos.y};
            st.pendingRecipeName = recipe.name;
            st.pendingRecipeId = recipe.id;
            st.pendingMachineId = selectedMachineId;
            openSubgraphPortChooser(st);
        } else {
            executeCommand(std::make_unique<AddNodeCommand>(
                recipe.name, recipe.id, static_cast<uint64_t>(-1),
                Vec2{nodePos.x, nodePos.y}, selectedMachineId, m_activeSubgraphId));
        }
        ImGui::CloseCurrentPopup();
        return;
    }

    executeCommand(std::make_unique<AddNodeCommand>(
        recipe.name, recipe.id, fromPort, Vec2{nodePos.x, nodePos.y}, selectedMachineId, m_activeSubgraphId));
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
        if (m_recipePicker.savedSortForPinContext) {
            m_recipePicker.sortKind = m_recipePicker.savedSortKind;
            m_recipePicker.customSortIndex = m_recipePicker.savedCustomSortIndex;
            m_recipePicker.sortDescending = m_recipePicker.savedSortDescending;
            m_recipePicker.savedSortForPinContext = false;
        }

        auto* detailContext = reinterpret_cast<ax::NodeEditor::Detail::EditorContext*>(m_context);
        bool isCreatingItem = false;
        if (detailContext && detailContext->GetItemCreator().m_IsActive) {
            isCreatingItem = true;
        }
        if (!isCreatingItem) {
            m_selectedPortId = static_cast<uint64_t>(-1);
            m_recipePickerProxyContext.reset();
        }
        if (!m_openReplaceRecipePickerDeferred) {
            m_recipePickerReplaceNodeId.reset();
        }
        return;
    }

    m_recipePickerOpen = true;
    m_recipePicker.popupSize = ImGui::GetWindowSize();

    // Validate Replace Recipe target mode (M6)
    const Node* replaceTargetNode = nullptr;
    if (m_recipePickerReplaceNodeId.has_value()) {
        replaceTargetNode = m_graph->getNode(*m_recipePickerReplaceNodeId);
        if (!replaceTargetNode || replaceTargetNode->isVirtualTerminal()) {
            m_recipePickerReplaceNodeId.reset();
            ImGui::CloseCurrentPopup();
            ImGui::EndPopup();
            return;
        }
    }
    const bool isReplaceMode = (replaceTargetNode != nullptr);

    // Resolve optional pin-drag context (real/portal pin OR subgraph proxy pin) before initializing popup state.
    std::string portResourceKey;
    bool portIsInput = false;
    bool hasActiveContext = false;
    if (!isReplaceMode && !m_recipePicker.contextDismissed) {
        if (m_selectedPortId != static_cast<uint64_t>(-1)) {
            if (const Port* p = m_graph->getPort(m_selectedPortId)) {
                portResourceKey = p->resource_key;
                portIsInput = m_graph->isInputPort(m_selectedPortId);
                hasActiveContext = !portResourceKey.empty();
            }
        } else if (m_recipePickerProxyContext.has_value()) {
            portResourceKey = m_recipePickerProxyContext->resource_key;
            portIsInput = !m_recipePickerProxyContext->is_output;
            hasActiveContext = !portResourceKey.empty();
        }
    }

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
        if (hasActiveContext) {
            if (!m_recipePicker.savedSortForPinContext) {
                m_recipePicker.savedSortKind = m_recipePicker.sortKind;
                m_recipePicker.savedCustomSortIndex = m_recipePicker.customSortIndex;
                m_recipePicker.savedSortDescending = m_recipePicker.sortDescending;
                m_recipePicker.savedSortForPinContext = true;
            }
            m_recipePicker.sortKind = gamedata::RecipePickerSortKind::Quantity;
            m_recipePicker.customSortIndex = -1;
            m_recipePicker.sortDescending = true;
        } else {
            if (m_recipePicker.savedSortForPinContext) {
                m_recipePicker.sortKind = m_recipePicker.savedSortKind;
                m_recipePicker.customSortIndex = m_recipePicker.savedCustomSortIndex;
                m_recipePicker.sortDescending = m_recipePicker.savedSortDescending;
                m_recipePicker.savedSortForPinContext = false;
            }
            if (m_recipePicker.sortKind == gamedata::RecipePickerSortKind::Quantity) {
                m_recipePicker.sortKind = gamedata::RecipePickerSortKind::Relevance;
                m_recipePicker.sortDescending = false;
            }
        }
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
        return m_recipeSearchState.update(gameData, recipeSearchIndex(), req);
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
    // Optional Replace Recipe Banner (M6)
    // ------------------------------------------------------------------------
    if (isReplaceMode) {
        ImGui::PushStyleColor(ImGuiCol_Text, colActiveText);
        const ImVec2 bMin = ImGui::GetCursorScreenPos();
        const float bW = ImGui::GetContentRegionAvail().x;
        const float bH = lineH + 10.0f;
        ImGui::GetWindowDrawList()->AddRectFilled(
            bMin, ImVec2(bMin.x + bW, bMin.y + bH),
            ImGui::GetColorU32(colActivePill), 4.0f);
        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + 5.0f);
        ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 8.0f);
        std::string bannerTxt = "Replacing recipe for: " + replaceTargetNode->name;
        if (replaceTargetNode->is_unresolved && !replaceTargetNode->selected_recipe_key.empty()) {
            bannerTxt += "  (missing: " + replaceTargetNode->selected_recipe_key + ")";
        }
        ImGui::TextUnformatted(bannerTxt.c_str());
        ImGui::PopStyleColor();
        ImGui::SetCursorScreenPos(ImVec2(bMin.x, bMin.y + bH + 4.0f));
    }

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
        const size_t totalVisibleRecipes = recipeSearchIndex().recipeCount();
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
        const char* kNewSubgraphBtnLabel = "+ Subgraph";
        const float newSgBtnW = (!hasActiveContext && !isReplaceMode)
            ? (ImGui::CalcTextSize(kNewSubgraphBtnLabel).x + ImGui::GetStyle().FramePadding.x * 2.0f + ImGui::GetStyle().ItemSpacing.x)
            : 0.0f;
        if (hasActiveContext) {
            contextRes = gameData.findResource(portResourceKey);
            const std::string resName = contextRes ? contextRes->name : portResourceKey;
            contextChipLabel = (portIsInput ? "Output: " : "Input: ") + resName;
            contextChipW = ImGui::CalcTextSize(contextChipLabel.c_str()).x + fontSize + 32.0f + ImGui::GetStyle().ItemSpacing.x;
        }

        const float searchW = std::max(
            140.0f,
            ImGui::GetContentRegionAvail().x - clearBtnW - contextChipW - newSgBtnW - countW - ImGui::GetStyle().ItemSpacing.x);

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
                hasActiveContext = false;
                if (m_recipePicker.sortKind == gamedata::RecipePickerSortKind::Quantity) {
                    if (m_recipePicker.savedSortForPinContext) {
                        m_recipePicker.sortKind = m_recipePicker.savedSortKind;
                        m_recipePicker.customSortIndex = m_recipePicker.savedCustomSortIndex;
                        m_recipePicker.sortDescending = m_recipePicker.savedSortDescending;
                    } else {
                        m_recipePicker.sortKind = gamedata::RecipePickerSortKind::Relevance;
                        m_recipePicker.customSortIndex = -1;
                        m_recipePicker.sortDescending = false;
                    }
                }
                m_recipePicker.savedSortForPinContext = false;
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
        } else if (!isReplaceMode) {
            ImGui::SameLine();
            ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
            if (ImGui::Button(kNewSubgraphBtnLabel, ImVec2(0.0f, frameH))) {
                const ImVec2 dropCanvas = ed::ScreenToCanvas(m_storedPopupPosition);
                createEmptySubgraphAt(Vec2{dropCanvas.x, dropCanvas.y});
                ImGui::CloseCurrentPopup();
            }
            ImGui::PopItemFlag();
            if (ImGui::IsItemHovered()) {
                hoveredTooltip = "Create an empty Subgraph container at this canvas location";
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
            case gamedata::RecipePickerSortKind::Quantity:  sortLabel = "Quantity"; break;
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
                    const bool switchingToQuantity =
                        (kind == gamedata::RecipePickerSortKind::Quantity &&
                         m_recipePicker.sortKind != gamedata::RecipePickerSortKind::Quantity);
                    m_recipePicker.sortKind = kind;
                    m_recipePicker.customSortIndex = customIdx;
                    if (switchingToQuantity) {
                        m_recipePicker.sortDescending = true;
                    }
                    m_recipePicker.focusSearchNextFrame = true;
                }
                if (sel) ImGui::SetItemDefaultFocus();
            };
            if (hasActiveContext) {
                sortItem("Quantity", gamedata::RecipePickerSortKind::Quantity, -1);
            }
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
                entry.label = recipeSearchIndex().categories()[ti];
                entry.iconMachineId = recipeSearchIndex().categoryIconMachineId(ti);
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

                    // Resolve visible compatible machines once per visible row (shared by extra_ports & Column 1).
                    std::string activeMachId = resolveSelectedPickerMachineId(recipe);
                    if (activeMachId.empty() && hasActiveContext && !m_recipePicker.contextDismissed &&
                        !portResourceKey.empty()) {
                        const gamedata::RecipeSearchContextKind ctxKind = portIsInput
                            ? gamedata::RecipeSearchContextKind::ProducingResource
                            : gamedata::RecipeSearchContextKind::ConsumingResource;
                        activeMachId = m_recipeSearchState.findCompatibleMachineForContext(
                            gameData, recipeSearchIndex(), recipeIdx, ctxKind, portResourceKey,
                            &resolvedGlobals, globalsRevision, &visibility);
                    }
                    std::vector<const Machine*> compatMachines;
                    compatMachines.reserve(recipe.compatible_machine_ids.size());
                    for (uint32_t mIdx : recipeSearchIndex().recipeMachines(recipeIdx)) {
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
                    const std::string primaryMachId = !compatMachines.empty() ? compatMachines[0]->id : std::string{};
                    const auto& visibleExtraPorts = m_recipeSearchState.evaluateVisibleExtraPorts(
                        gameData, recipeSearchIndex(), recipeIdx, primaryMachId,
                        &resolvedGlobals, globalsRevision);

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
                        inChips.reserve(recipe.in.size() + visibleExtraPorts.size());
                        for (const auto& p : recipe.in) {
                            inChips.push_back(measurePortChip(p));
                        }
                        for (const auto& ep : visibleExtraPorts) {
                            if (ep.dir == "out") continue;
                            gamedata::RecipePort synth;
                            synth.res = ep.resource;
                            synth.amount = ep.amount_per_craft;
                            synth.chance = 1.0;
                            inChips.push_back(measurePortChip(synth));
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
                        outChips.reserve(recipe.out.size() + visibleExtraPorts.size());
                        for (const auto& p : recipe.out) {
                            outChips.push_back(measurePortChip(p));
                        }
                        for (const auto& ep : visibleExtraPorts) {
                            if (ep.dir != "out") continue;
                            gamedata::RecipePort synth;
                            synth.res = ep.resource;
                            synth.amount = ep.amount_per_craft;
                            synth.chance = 1.0;
                            outChips.push_back(measurePortChip(synth));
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
    if (m_contextPinCurrentExpr == m_contextPinInitialEditExpr) {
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
    m_contextPinInitialEditExpr = currentExpr;
    m_contextPinEdited = false;
    m_pinMathSession.edited = false;
    if (auto port = m_graph->getPort(IdUtils::fromPinId(m_contextPinId))) {
        executeCommand(std::make_unique<SetPortConstraintCommand>(
            port->id, originalExpr, originalUnit, currentExpr, currentUnit));
    }
}

void FactoryNodeEditor::commitActiveMachineConstraintEdit() {
    if (!m_isMachineConstraintPopoverInitialized || !m_machineConstraintEdited || !m_machineConstraintCurrentValid ||
        m_machineConstraintCurrentExpr == m_machineConstraintOriginalExpr) {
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

    auto drawInlineRowLabel = [&](float totalW, float labelFraction) -> float {
        const float lblW = std::max(32.0f, std::floor(totalW * labelFraction));
        const float gap = 4.0f;
        const std::string trunc = truncateTextToWidth(baseLabel, lblW);
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("%s", trunc.c_str());
        handleHoverParamTooltip(pdef, hoveredTooltipOut, true);
        ImGui::SetCursorScreenPos(ImVec2(pos.x + lblW + gap, pos.y));
        return std::max(36.0f, totalW - lblW - gap);
    };

    switch (pdef.type) {
        case gamedata::ParameterType::Number: {
            float controlWidth = itemWidth;
            if (inNodeBody) {
                controlWidth = drawInlineRowLabel(itemWidth > 0.0f ? itemWidth : 148.0f, 0.42f);
            } else {
                ImGui::TextUnformatted(fullLabel.c_str());
                handleHoverParamTooltip(pdef, hoveredTooltipOut, inNodeBody);
            }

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
            scfg.width = controlWidth;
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
            float controlWidth = itemWidth;
            if (inNodeBody) {
                controlWidth = drawInlineRowLabel(itemWidth > 0.0f ? itemWidth : 148.0f, 0.42f);
            } else {
                ImGui::TextUnformatted(fullLabel.c_str());
                handleHoverParamTooltip(pdef, hoveredTooltipOut, inNodeBody);
            }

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
            scfg.width = controlWidth;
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
            const std::string cbLabel = inNodeBody
                ? truncateTextToWidth(baseLabel, std::max(32.0f, (itemWidth > 0.0f ? itemWidth : 148.0f) - 22.0f))
                : fullLabel;
            if (ImGui::Checkbox(cbLabel.c_str(), &bVal)) {
                commitDiscrete(gamedata::ParamValue::boolean(bVal));
            }
            handleHoverParamTooltip(pdef, hoveredTooltipOut, inNodeBody);
            break;
        }

        case gamedata::ParameterType::Enum:
        case gamedata::ParameterType::ResourceChoice: {
            float controlWidth = itemWidth;
            if (inNodeBody && !isGlobal) {
                controlWidth = drawInlineRowLabel(itemWidth > 0.0f ? itemWidth : 114.0f, 0.58f);
            } else {
                ImGui::TextUnformatted(inNodeBody ? baseLabel.c_str() : fullLabel.c_str());
                handleHoverParamTooltip(pdef, hoveredTooltipOut, inNodeBody);
            }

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
                float btnWidth = (controlWidth > 0.0f ? controlWidth : 86.0f);
                if (selectedTex != 0) {
                    const float iconH = std::min(frameH, 16.0f);
                    ImGui::Image(selectedTex, ImVec2(iconH, iconH));
                    handleEnumComboHover();
                    ImGui::SameLine(0.0f, 3.0f);
                    btnWidth = std::max(32.0f, btnWidth - (iconH + 3.0f));
                }
                const std::string truncPrev = truncateTextToWidth(preview, std::max(16.0f, btnWidth - 8.0f));
                std::string btnText = truncPrev + "##choice";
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
            const size_t slotCount = ui.slot_count;
            if (!inNodeBody) {
                ImGui::TextUnformatted(fullLabel.c_str());
                handleHoverParamTooltip(pdef, hoveredTooltipOut, false);
            }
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

            if (inNodeBody && !isGlobal) {
                // Single-row compact slot chips strictly fitting within kBodyRowHeight (D-UI-14)
                const float chipH = std::min(18.0f, frameH);
                const float gap = 2.0f;
                const float maxChipsW = availW;
                const float chipW = std::clamp((maxChipsW - gap * static_cast<float>(slotCount - 1)) /
                                               static_cast<float>(slotCount), 18.0f, 36.0f);
                float usedW = 0.0f;
                for (size_t i = 0; i < slotCount; ++i) {
                    if (i > 0) {
                        if (usedW + gap + chipW > maxChipsW + 0.5f) break;
                        ImGui::SameLine(0.0f, gap);
                        usedW += gap;
                    }
                    ImGui::PushID(static_cast<int>(i));
                    const bool hasSlotKey = curSlots[i].has_value() && !curSlots[i]->empty();
                    const std::string slotLabel = hasSlotKey ? getOptionDisplayLabel(os, *curSlots[i]) : "-";
                    const ImTextureID slotTex = hasSlotKey
                        ? IconCache::instance().getOptionIconIfReady(m_iconPackageId, pdef.option_set, *curSlots[i])
                        : 0;
                    const ImVec2 cPos = ImGui::GetCursorScreenPos();
                    if (ImGui::Button("##slot_compact", ImVec2(chipW, chipH))) {
                        ImVec2 bl(cPos.x, cPos.y + chipH);
                        m_pendingBodyParamPopup = PendingParamPopup{
                            true, nodeId, pdef.id, static_cast<int>(i), ed::CanvasToScreen(bl)};
                    }
                    if (ImDrawList* dl = ImGui::GetWindowDrawList()) {
                        if (slotTex != 0) {
                            const float iSz = std::min(chipW - 4.0f, chipH - 2.0f);
                            dl->AddImage(slotTex,
                                         ImVec2(cPos.x + (chipW - iSz) * 0.5f, cPos.y + (chipH - iSz) * 0.5f),
                                         ImVec2(cPos.x + (chipW + iSz) * 0.5f, cPos.y + (chipH + iSz) * 0.5f));
                        } else {
                            const std::string shortLbl = truncateTextToWidth(slotLabel, chipW - 4.0f);
                            const ImVec2 tSz = ImGui::CalcTextSize(shortLbl.c_str());
                            dl->AddText(ImVec2(cPos.x + (chipW - tSz.x) * 0.5f, cPos.y + (chipH - tSz.y) * 0.5f),
                                        ImGui::GetColorU32(hasSlotKey ? ImGuiCol_Text : ImGuiCol_TextDisabled),
                                        shortLbl.c_str());
                        }
                    }
                    if (ImGui::IsItemHovered()) {
                        handleHoverTooltipText(
                            buildSlotChipTooltipText(pdef, os, curSlots[i]),
                            hoveredTooltipOut, true);
                    }
                    ImGui::PopID();
                    usedW += chipW;
                }
                break;
            }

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
                    ImGui::OpenPopup("##slot_picker");
                }
                handleSlotChipHover();

                if (ImGui::IsPopupOpen("##slot_picker")) {
                    ImGui::SetNextWindowSizeConstraints(ImVec2(180.0f, 0.0f), ImVec2(420.0f, 360.0f));
                }
                if (ImGui::BeginPopup("##slot_picker")) {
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

std::string FactoryNodeEditor::formatVisualLinkPillText(const VisualLinkView& vl) const {
    if (vl.aggregate_state == WireState::INVALID) {
        return "Mismatch";
    }
    std::string text = formatResourceValueWithUnit(*m_graph, vl.resource_key, vl.total_rate);
    if (vl.is_bundled()) {
        text += " (" + std::to_string(vl.connection_ids.size()) + ")";
    }
    return text;
}

std::string FactoryNodeEditor::buildVisualLinkTooltipText(
    const VisualLinkView& vl, bool hoveringWaypoint, bool hoveringLinkLabel) const {
    const auto& gameData = m_graph->getGameData();
    const Resource* res = gameData.findResource(vl.resource_key);
    std::string tip = res ? res->name : vl.resource_key;
    if (tip.empty()) {
        tip = "Crossing Connection";
    }
    if (vl.is_bundled()) {
        tip += " (Bundled: " + std::to_string(vl.connection_ids.size()) + " wires)";
    }
    tip += "\nFlow: " + formatResourceValueWithUnit(*m_graph, vl.resource_key, vl.total_rate);
    if (vl.aggregate_state == WireState::INVALID) {
        tip += "\nStatus: Invalid (resource mismatch)";
    } else if (vl.aggregate_state == WireState::INACTIVE) {
        tip += "\nStatus: Inactive (endpoint muted or blocked)";
    }
    if (vl.is_bundled()) {
        constexpr size_t kMaxListedWires = 8;
        tip += "\nUnderlying wires:";
        size_t shown = 0;
        for (uint64_t connId : vl.connection_ids) {
            if (shown >= kMaxListedWires) {
                tip += "\n  ... and " + std::to_string(vl.connection_ids.size() - shown) + " more";
                break;
            }
            const Connection* c = m_graph->getConnection(connId);
            if (!c) continue;
            const Port* fp = m_graph->getPort(c->from_port);
            const Port* tp = m_graph->getPort(c->to_port);
            const Node* fn = fp ? m_graph->getNode(fp->node_id) : nullptr;
            const Node* tn = tp ? m_graph->getNode(tp->node_id) : nullptr;
            const std::string fromName = fn ? fn->name : ("Port " + std::to_string(c->from_port));
            const std::string toName = tn ? tn->name : ("Port " + std::to_string(c->to_port));
            tip += "\n  " + fromName + " -> " + toName + ": " +
                   formatResourceValueWithUnit(*m_graph, c->resource_key, c->rate);
            if (c->state == WireState::INVALID) {
                tip += " [Mismatch]";
            } else if (c->state == WireState::INACTIVE) {
                tip += " [Inactive]";
            }
            ++shown;
        }
    }
    if (hoveringWaypoint) {
        tip += "\nWaypoint: Drag to move · Double-click or Delete to remove";
    } else if (hoveringLinkLabel) {
        tip += "\nDrag label to route wire";
    }
    return tip;
}

std::string FactoryNodeEditor::buildSubgraphCardTooltipText(
    const Subgraph& sg, const SubgraphCardView& card) const {
    const auto& gameData = m_graph->getGameData();
    std::string tip = sg.name.empty() ? ("Subgraph " + std::to_string(sg.id)) : sg.name;
    if (sg.parent_id != kRootSubgraphId) {
        tip += "\nPath: " + formatFullSubgraphBreadcrumbPath(*m_graph, sg.id);
    }

    const size_t totalNodes = card.total_recipe_nodes + card.total_virtual_terminals;
    tip += "\nNodes: " + std::to_string(totalNodes);
    if (card.total_nested_subgraphs > 0) {
        tip += " · Subgraphs: " + std::to_string(card.total_nested_subgraphs);
    }

    if (card.is_effectively_muted) {
        if (!sg.muted) {
            if (const auto ancId = m_graph->getEffectiveMutingAncestor(sg.id); ancId.has_value()) {
                if (const Subgraph* anc = m_graph->getSubgraph(*ancId)) {
                    tip += "\nStatus: Muted by parent '" + anc->name + "'";
                } else {
                    tip += "\nStatus: Muted";
                }
            } else {
                tip += "\nStatus: Muted";
            }
        } else {
            tip += "\nStatus: Muted";
        }
    } else if (card.health != SubgraphHealth::Ok) {
        tip += std::string("\nStatus: ") + subgraphHealthLabel(card.health);
    }

    for (const auto& mt : card.summary_metrics) {
        if (!mt.has_value) continue;
        if (const auto* mdef = gameData.findMetric(mt.metric_id)) {
            const std::string lbl = !mdef->label.empty() ? mdef->label : mdef->id;
            tip += "\n" + lbl + ": " + formatMetricValueString(*mdef, mt.value, *m_graph);
        }
    }
    tip += "\nDouble-click or press E to step in";
    return tip;
}

std::string FactoryNodeEditor::buildProxyPinTooltipText(
    const Subgraph& sg, const ProxyPinView& pin) const {
    const auto& gameData = m_graph->getGameData();
    const Resource* res = gameData.findResource(pin.resource_key);
    std::string tip = (res ? res->name : pin.resource_key) +
                      (pin.is_output ? " (Subgraph Output)" : " (Subgraph Input)");
    if (!sg.name.empty()) {
        tip += "\nSubgraph: " + sg.name;
    }
    if (pin.has_crossing_wires) {
        tip += "\nCrossing flow: " + formatResourceValueWithUnit(*m_graph, pin.resource_key, pin.wired_rate) +
               " (" + std::to_string(pin.crossing_connection_ids.size()) +
               (pin.crossing_connection_ids.size() == 1 ? " wire)" : " wires)");
    }
    if (pin.has_unwired_ports) {
        tip += "\nUnwired inner flow: " + formatResourceValueWithUnit(*m_graph, pin.resource_key, pin.unwired_rate) +
               " (" + std::to_string(pin.unwired_port_ids.size()) +
               (pin.unwired_port_ids.size() == 1 ? " port)" : " ports)");
    }
    if (pin.has_stub_terminals) {
        tip += "\nInternal " + std::string(pin.is_output ? "Export" : "Import") + " stub: " +
               formatResourceValueWithUnit(*m_graph, pin.resource_key, pin.stub_rate) +
               " (" + std::to_string(pin.stub_terminal_ids.size()) +
               (pin.stub_terminal_ids.size() == 1 ? " terminal)" : " terminals)") +
               "\nDrop a wire here to replace with an external " +
               std::string(pin.is_output ? "consumer" : "supply");
    }
    if (pin.is_output && pin.excess_rate > 1e-4) {
        tip += "\nExcess: " + formatResourceValueWithUnit(*m_graph, pin.resource_key, pin.excess_rate);
    }
    tip += "\nInner ports: " + std::to_string(pin.underlying_port_ids.size());
    if (pin.has_formula_error) {
        tip += "\nStatus: Invalid constraint formula";
    } else if (pin.is_bottlenecked) {
        char satBuf[64];
        if (pin.min_goal_saturation >= 0.0) {
            snprintf(satBuf, sizeof(satBuf), "\nStatus: Bottlenecked (%.1f%%)", pin.min_goal_saturation * 100.0);
            tip += satBuf;
        } else {
            tip += "\nStatus: Bottlenecked";
        }
    }
    return tip;
}

std::string FactoryNodeEditor::buildPortalTooltipText(const BoundaryPortalView& portal) const {
    const auto& gameData = m_graph->getGameData();
    const Resource* res = gameData.findResource(portal.resource_key);
    const Node* peerNode = m_graph->getNode(portal.peer_node_id);
    const std::string peerName = peerNode ? peerNode->name : portal.peer_label;

    std::string tip = formatFullSubgraphBreadcrumbPath(*m_graph, portal.peer_subgraph_id, peerName);
    tip += "\nResource: " + (res ? res->name : portal.resource_key);
    tip += "\nFlow: " + formatResourceValueWithUnit(*m_graph, portal.resource_key, portal.total_rate);
    tip += "\nWires: " + std::to_string(portal.connection_ids.size());
    if (portal.aggregate_state == WireState::INVALID) {
        tip += "\nStatus: Invalid (resource mismatch)";
    } else if (portal.peer_muted || portal.aggregate_state == WireState::INACTIVE) {
        tip += "\nStatus: Inactive / Muted";
    }
    tip += "\nDouble-click or press E to jump to peer";
    return tip;
}

std::string FactoryNodeEditor::buildPinTooltipText(
    const Port& port, const Resource& res, bool hasExcess) const {
    const std::string& resKey = !port.resource_key.empty() ? port.resource_key : res.id;
    std::string tip = res.name;
    tip += "\nFlow: " + formatResourceValueWithUnit(*m_graph, resKey, port.rate);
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
    if (m_solver->isGoalBottlenecked(port.id)) {
        const std::string causeStr = formatBottleneckCausesSummary(
            *m_graph, m_solver->getPortBottleneckCauses(port.id));
        if (!causeStr.empty()) {
            tip += "\n" + causeStr;
        }
    }
    if (m_solver->isPortBindingCap(port.id)) {
        tip += "\nActive bottleneck cap (limiting a goal)";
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

    if (node.isVirtualTerminal()) {
        const bool isSource = (node.kind == NodeKind::ResourceSource);
        std::string tip = node.name;
        tip += isSource ? "\nType: Resource Import (Virtual Source)"
                        : "\nType: Resource Export (Virtual Sink)";
        const Resource* res = gameData.findResource(node.virtual_resource_key);
        tip += "\nResource: " + (res ? res->name : node.virtual_resource_key);
        if (node.muted) {
            tip += "\nStatus: MUTED";
        }
        if (node.is_unresolved) {
            tip += "\nStatus: UNRESOLVED (missing resource '" + node.virtual_resource_key + "')";
        }
        const auto& portIds = isSource ? node.output_ports : node.input_ports;
        if (!portIds.empty()) {
            if (const Port* p = m_graph->getPort(portIds.front())) {
                if (res) {
                    const std::string pinSub = buildPinTooltipText(*p, *res, p->excess_rate > 1e-4);
                    // Append everything after the resource name first line
                    const size_t nl = pinSub.find('\n');
                    if (nl != std::string::npos) {
                        tip += pinSub.substr(nl);
                    }
                } else {
                    tip += "\nFlow: " + numfmt::formatNumber(p->rate, m_graph->getDisplayPrecision());
                }
            }
        }
        return tip;
    }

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
        if (m_solver->isNodeGoalBottlenecked(node.id)) {
            const std::string causeStr = formatBottleneckCausesSummary(
                *m_graph, m_solver->getNodeBottleneckCauses(node.id));
            if (!causeStr.empty()) {
                tip += "\n" + causeStr;
            }
        }
        if (m_solver->isNodeMachineBindingCap(node.id)) {
            tip += "\nActive bottleneck cap (limiting a goal)";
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
        ImGui::TextDisabled("No active metrics.");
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
                std::vector<uint64_t> inActiveScope;
                inActiveScope.reserve(row.contributing_node_ids.size());
                for (uint64_t nid : row.contributing_node_ids) {
                    if (const Node* n = m_graph->getNode(nid); n && n->subgraph_id == m_activeSubgraphId) {
                        inActiveScope.push_back(nid);
                    }
                }
                if (doubleClicked) {
                    if (inActiveScope.empty()) {
                        focusNode(row.contributing_node_ids.front(), /*zoomToFit=*/true);
                    } else if (inActiveScope.size() == 1) {
                        focusNode(inActiveScope.front(), /*zoomToFit=*/true);
                    } else {
                        selectNodes(inActiveScope, /*append=*/false);
                        fitSelection();
                    }
                } else if (!inActiveScope.empty()) {
                    selectNodes(inActiveScope, ImGui::GetIO().KeyShift);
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

    auto handleNodeListClick = [&](const std::vector<uint64_t>& nodeIds, bool doubleClicked) {
        if (nodeIds.empty()) return;
        std::vector<uint64_t> inActiveScope;
        inActiveScope.reserve(nodeIds.size());
        for (uint64_t nid : nodeIds) {
            if (const Node* n = m_graph->getNode(nid); n && n->subgraph_id == m_activeSubgraphId) {
                inActiveScope.push_back(nid);
            }
        }
        if (doubleClicked) {
            if (inActiveScope.empty()) {
                focusNode(nodeIds.front(), /*zoomToFit=*/true);
            } else if (inActiveScope.size() == 1) {
                focusNode(inActiveScope.front(), /*zoomToFit=*/true);
            } else {
                selectNodes(inActiveScope, /*append=*/false);
                fitSelection();
            }
        } else if (!inActiveScope.empty()) {
            selectNodes(inActiveScope, ImGui::GetIO().KeyShift);
        }
    };

    auto drawRightColumns = [&](ImDrawList* dl, float midY, float xRightStart,
                                double roundedVal, double exactVal,
                                bool hasMetric, const gamedata::MetricTotal& metricVal) -> float {
        float xRight = xRightStart;
        if (secDef.row.show_rounded) {
            const std::string roundText = numfmt::formatNumber(
                roundedVal, numfmt::DisplayPrecision::Fixed0);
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
                exactVal, m_graph->getDisplayPrecision());
            const ImVec2 sz = mathFont
                ? mathFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, exactText.c_str())
                : ImGui::CalcTextSize(exactText.c_str());
            xRight -= sz.x;
            dl->AddText(mathFont, fontSize, ImVec2(xRight, midY - sz.y * 0.5f),
                        ImGui::GetColorU32(pal.textMuted), exactText.c_str());
            xRight -= 8.0f;
        }

        if (inlineMetricDef != nullptr && hasMetric) {
            const std::string mText = metricVal.has_value
                ? formatMetricValueString(
                      *inlineMetricDef,
                      metricVal.split_sign ? metricVal.net_sum : metricVal.value,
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
        return xRight;
    };

    auto drawBadgePill = [&](ImDrawList* dl, float bx, float midY,
                             const std::string& badgeText,
                             const std::string& badgeColorHex,
                             const std::string& optSet,
                             const std::string& optKey,
                             ImVec2 badgeTextSize,
                             float badgeTotalW,
                             ImTextureID badgeOptIcon,
                             float badgeMiniIcon) {
        (void)optSet;
        (void)optKey;
        const float pillH = badgeTextSize.y + 3.0f;
        const float by = midY - pillH * 0.5f;
        ImVec4 accent = pal.textMuted;
        ImVec4 bgCol = pal.frameBg;
        ImVec4 borderCol = pal.borderStrong;
        ImVec4 parsed;
        if (parseHexColorRgb(badgeColorHex, parsed)) {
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
                    ImGui::GetColorU32(accent), badgeText.c_str());
    };

    auto drawLeafRow = [&](const GroupBreakdownRow& row, int rowId,
                           bool isTreeChild, bool isLastChild, float treeGuideX) {
        ImGui::PushID(rowId);

        const ImVec2 rowMin = ImGui::GetCursorScreenPos();
        const float availW = std::max(80.0f, ImGui::GetContentRegionAvail().x);
        const float curRowH = isTreeChild ? std::max(21.0f, fontSize + 5.0f) : rowH;

        const bool clicked = ImGui::Selectable(
            "##gb_row", false, ImGuiSelectableFlags_AllowDoubleClick, ImVec2(availW, curRowH));
        const bool doubleClicked = clicked && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
        if (clicked) {
            handleNodeListClick(row.node_ids, doubleClicked);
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
        const float midY = rowMin.y + curRowH * 0.5f;

        if (isTreeChild) {
            // Subtle vertical & horizontal tree connector lines (├── / └──)
            const ImU32 guideCol = ImGui::GetColorU32(pal.borderStrong);
            const float gx = treeGuideX;
            const float vEndY = isLastChild ? midY : (rowMin.y + curRowH);
            dl->AddLine(ImVec2(gx, rowMin.y), ImVec2(gx, vEndY), guideCol, 1.0f);
            dl->AddLine(ImVec2(gx, midY), ImVec2(gx + 10.0f, midY), guideCol, 1.0f);
            xLeft = gx + 14.0f;
        }

        // 1. Icon (on flat rows, or on tree children when a distinct variant/param icon exists)
        const float curIconSize = isTreeChild ? std::max(14.0f, fontSize * 0.92f) : iconSize;
        if (!isTreeChild) {
            if (row.icon_mode == gamedata::GroupRowIconMode::NodeIcon ||
                row.icon_mode == gamedata::GroupRowIconMode::Machine) {
                if (const Machine* mach = gameData.findMachine(row.machine_key)) {
                    ImTextureID icon = (row.icon_mode == gamedata::GroupRowIconMode::NodeIcon &&
                                        !row.variant_icon_id.empty())
                        ? IconCache::instance().getMachineIcon(m_iconPackageId, *mach, row.variant_icon_id)
                        : IconCache::instance().getMachineIcon(m_iconPackageId, *mach);
                    const float iconY = rowMin.y + (curRowH - curIconSize) * 0.5f;
                    dl->AddImage(icon, ImVec2(xLeft, iconY), ImVec2(xLeft + curIconSize, iconY + curIconSize));
                    xLeft += curIconSize + 6.0f;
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
                    const float iconY = rowMin.y + (curRowH - curIconSize) * 0.5f;
                    dl->AddImage(icon, ImVec2(xLeft, iconY), ImVec2(xLeft + curIconSize, iconY + curIconSize));
                    xLeft += curIconSize + 6.0f;
                }
            }
        } else if (row.icon_mode == gamedata::GroupRowIconMode::NodeIcon && !row.variant_icon_id.empty()) {
            if (const Machine* mach = gameData.findMachine(row.machine_key)) {
                ImTextureID icon = IconCache::instance().getMachineIcon(m_iconPackageId, *mach, row.variant_icon_id);
                const float iconY = rowMin.y + (curRowH - curIconSize) * 0.5f;
                dl->AddImage(icon, ImVec2(xLeft, iconY), ImVec2(xLeft + curIconSize, iconY + curIconSize));
                xLeft += curIconSize + 5.0f;
            }
        }

        // 2. Right-aligned numeric columns
        const float xRight = drawRightColumns(
            dl, midY, rowMin.x + availW - padX,
            row.rounded_machines, row.exact_machines,
            row.has_inline_metric, row.inline_metric);

        // 3. Label / Badge Pill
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

        if (isTreeChild) {
            if (badgeTotalW > 0.0f) {
                drawBadgePill(dl, xLeft, midY, row.badge_text, row.badge_color,
                              row.badge_option_set, row.badge_option_key,
                              badgeTextSize, badgeTotalW, badgeOptIcon, badgeMiniIcon);
            } else {
                const char* fallbackLbl = "(Default)";
                const ImVec2 sz = uiFont
                    ? uiFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, fallbackLbl)
                    : ImGui::CalcTextSize(fallbackLbl);
                const ImVec4 clip(xLeft, rowMin.y, std::max(xLeft, xRight - 4.0f), rowMin.y + curRowH);
                dl->AddText(uiFont, fontSize, ImVec2(xLeft, midY - sz.y * 0.5f),
                            ImGui::GetColorU32(pal.textMuted), fallbackLbl, nullptr, 0.0f, &clip);
            }
        } else {
            const ImVec2 labelSize = uiFont
                ? uiFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, row.label.c_str())
                : ImGui::CalcTextSize(row.label.c_str());
            const bool drawBadge = (badgeTotalW > 0.0f) && (xLeft + 28.0f + badgeTotalW + 6.0f < xRight);
            const float labelMaxX = drawBadge
                ? std::min(xLeft + labelSize.x, xRight - badgeTotalW - 6.0f)
                : std::max(xLeft, xRight - 4.0f);

            const ImVec4 labelClip(xLeft, rowMin.y, std::max(xLeft, labelMaxX), rowMin.y + curRowH);
            dl->AddText(uiFont, fontSize, ImVec2(xLeft, midY - labelSize.y * 0.5f),
                        ImGui::GetColorU32(pal.textPrimary),
                        row.label.c_str(), nullptr, 0.0f, &labelClip);

            if (drawBadge) {
                drawBadgePill(dl, labelMaxX + 5.0f, midY, row.badge_text, row.badge_color,
                              row.badge_option_set, row.badge_option_key,
                              badgeTextSize, badgeTotalW, badgeOptIcon, badgeMiniIcon);
            }
        }

        ImGui::PopID();
    };

    ImGui::PushID(panelSlot * 1024 + static_cast<int>(sectionIdx));

    // When multi-key group_by is active (e.g. [machine.id, param.voltage_tier]), group rows
    // sharing a primary bucket key into a collapsible tree whenever a parent has 2+ sub-buckets.
    if (secDef.group_by.size() > 1) {
        struct ParentGroup {
            std::string primary_key;
            std::string label;
            std::string machine_key;
            gamedata::GroupRowIconMode icon_mode = gamedata::GroupRowIconMode::NodeIcon;
            std::vector<size_t> child_indices;
            double total_exact = 0.0;
            double total_rounded = 0.0;
            bool has_inline_metric = false;
            gamedata::MetricTotal inline_metric;
            std::vector<uint64_t> all_node_ids;
        };

        std::unordered_map<std::string, size_t> parentIndex;
        std::vector<ParentGroup> parents;
        parents.reserve(groups.size());

        for (size_t ri = 0; ri < groups.size(); ++ri) {
            const GroupBreakdownRow& row = groups[ri];
            const size_t sep = row.bucket_key.find('\0');
            const std::string primaryKey = (sep == std::string::npos)
                ? row.bucket_key
                : row.bucket_key.substr(0, sep);

            auto [it, inserted] = parentIndex.emplace(primaryKey, parents.size());
            if (inserted) {
                ParentGroup pg;
                pg.primary_key = primaryKey;
                pg.label = row.label;
                pg.machine_key = row.machine_key;
                pg.icon_mode = row.icon_mode;
                parents.push_back(std::move(pg));
            }
            ParentGroup& pg = parents[it->second];
            pg.child_indices.push_back(ri);
            pg.total_exact += row.exact_machines;
            pg.total_rounded += row.rounded_machines;
            pg.all_node_ids.insert(pg.all_node_ids.end(), row.node_ids.begin(), row.node_ids.end());
            if (row.has_inline_metric) {
                if (!pg.has_inline_metric) {
                    pg.has_inline_metric = true;
                    pg.inline_metric = row.inline_metric;
                } else if (row.inline_metric.has_value) {
                    pg.inline_metric.has_value = true;
                    pg.inline_metric.value += row.inline_metric.value;
                    pg.inline_metric.net_sum += row.inline_metric.net_sum;
                    pg.inline_metric.positive_sum += row.inline_metric.positive_sum;
                    pg.inline_metric.negative_sum += row.inline_metric.negative_sum;
                }
            }
        }

        // Re-sort parent groups according to the section's configured sort order
        std::sort(parents.begin(), parents.end(), [&](const ParentGroup& a, const ParentGroup& b) {
            constexpr double kEps = 1e-9;
            auto tieBreak = [&]() {
                if (a.label != b.label) return a.label < b.label;
                return a.primary_key < b.primary_key;
            };
            switch (secDef.sort) {
                case gamedata::GroupBreakdownSort::RoundedDesc:
                    if (std::abs(a.total_rounded - b.total_rounded) > kEps) return a.total_rounded > b.total_rounded;
                    if (std::abs(a.total_exact - b.total_exact) > kEps) return a.total_exact > b.total_exact;
                    return tieBreak();
                case gamedata::GroupBreakdownSort::RoundedAsc:
                    if (std::abs(a.total_rounded - b.total_rounded) > kEps) return a.total_rounded < b.total_rounded;
                    if (std::abs(a.total_exact - b.total_exact) > kEps) return a.total_exact < b.total_exact;
                    return tieBreak();
                case gamedata::GroupBreakdownSort::ExactDesc:
                    if (std::abs(a.total_exact - b.total_exact) > kEps) return a.total_exact > b.total_exact;
                    return tieBreak();
                case gamedata::GroupBreakdownSort::ExactAsc:
                    if (std::abs(a.total_exact - b.total_exact) > kEps) return a.total_exact < b.total_exact;
                    return tieBreak();
                case gamedata::GroupBreakdownSort::LabelAsc:
                    return tieBreak();
                case gamedata::GroupBreakdownSort::LabelDesc:
                    if (a.label != b.label) return a.label > b.label;
                    return a.primary_key > b.primary_key;
                case gamedata::GroupBreakdownSort::MetricDesc: {
                    const double va = a.inline_metric.split_sign ? a.inline_metric.net_sum : a.inline_metric.value;
                    const double vb = b.inline_metric.split_sign ? b.inline_metric.net_sum : b.inline_metric.value;
                    if (std::abs(va - vb) > kEps) return va > vb;
                    return tieBreak();
                }
                case gamedata::GroupBreakdownSort::MetricAsc: {
                    const double va = a.inline_metric.split_sign ? a.inline_metric.net_sum : a.inline_metric.value;
                    const double vb = b.inline_metric.split_sign ? b.inline_metric.net_sum : b.inline_metric.value;
                    if (std::abs(va - vb) > kEps) return va < vb;
                    return tieBreak();
                }
            }
            return tieBreak();
        });

        ImGuiStorage* storage = ImGui::GetStateStorage();
        for (size_t pi = 0; pi < parents.size(); ++pi) {
            const ParentGroup& pg = parents[pi];
            if (pg.child_indices.size() == 1) {
                const size_t ci = pg.child_indices[0];
                drawLeafRow(groups[ci], static_cast<int>(ci), false, false, 0.0f);
                continue;
            }

            // Collapsible parent row for machines spanning 2+ tiers / sub-buckets
            ImGui::PushID(pg.primary_key.c_str());
            const ImGuiID openKey = ImGui::GetID("##gb_tree_open");
            bool isOpen = storage->GetBool(openKey, true);

            const ImVec2 rowMin = ImGui::GetCursorScreenPos();
            const float availW = std::max(80.0f, ImGui::GetContentRegionAvail().x);
            const float chevronZoneW = 18.0f;

            const bool clicked = ImGui::Selectable(
                "##gb_parent", false, ImGuiSelectableFlags_AllowDoubleClick, ImVec2(availW, rowH));
            const bool doubleClicked = clicked && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
            if (clicked) {
                const float relX = ImGui::GetMousePos().x - rowMin.x;
                if (relX <= chevronZoneW + 4.0f) {
                    isOpen = !isOpen;
                    storage->SetBool(openKey, isOpen);
                } else {
                    handleNodeListClick(pg.all_node_ids, doubleClicked);
                }
            }

            if (ImGui::IsItemHovered()) {
                ImGui::BeginTooltip();
                ImGui::Text("%s (%zu %s · %zu tiers)",
                            pg.label.c_str(),
                            pg.all_node_ids.size(),
                            pg.all_node_ids.size() == 1 ? "node" : "nodes",
                            pg.child_indices.size());
                {
                    ScopedFont mf(mathFont);
                    const std::string exactStr = numfmt::formatNumber(
                        pg.total_exact, m_graph->getDisplayPrecision());
                    const std::string roundStr = numfmt::formatNumber(
                        pg.total_rounded, numfmt::DisplayPrecision::Fixed0);
                    ImGui::TextDisabled("Total: %s exact  /  %s rounded",
                                        exactStr.c_str(), roundStr.c_str());
                }
                ImGui::Separator();
                for (size_t ci : pg.child_indices) {
                    const GroupBreakdownRow& child = groups[ci];
                    const std::string subLbl = child.badge_text.empty() ? "(Default)" : child.badge_text;
                    const std::string rStr = numfmt::formatNumber(
                        child.rounded_machines, numfmt::DisplayPrecision::Fixed0);
                    const std::string eStr = numfmt::formatNumber(
                        child.exact_machines, m_graph->getDisplayPrecision());
                    ImGui::BulletText("%s: %s (%s)", subLbl.c_str(), rStr.c_str(), eStr.c_str());
                }
                ImGui::Separator();
                ImGui::TextDisabled("Click arrow to expand/collapse · Click row to select all");
                ImGui::EndTooltip();
            }

            ImDrawList* dl = ImGui::GetWindowDrawList();
            const float padX = 4.0f;
            const float midY = rowMin.y + rowH * 0.5f;
            const float chevronCenterX = rowMin.x + padX + 6.0f;
            ui_icons::drawChevron(
                dl, ImVec2(chevronCenterX, midY), 8.0f,
                ImGui::GetColorU32(pal.textMuted),
                isOpen ? ui_icons::ChevronDir::Down : ui_icons::ChevronDir::Right,
                1.4f);

            float xLeft = rowMin.x + chevronZoneW;
            if (pg.icon_mode == gamedata::GroupRowIconMode::NodeIcon ||
                pg.icon_mode == gamedata::GroupRowIconMode::Machine) {
                if (const Machine* mach = gameData.findMachine(pg.machine_key)) {
                    ImTextureID icon = IconCache::instance().getMachineIcon(m_iconPackageId, *mach);
                    const float iconY = rowMin.y + (rowH - iconSize) * 0.5f;
                    dl->AddImage(icon, ImVec2(xLeft, iconY), ImVec2(xLeft + iconSize, iconY + iconSize));
                    xLeft += iconSize + 6.0f;
                }
            }

            const float xRight = drawRightColumns(
                dl, midY, rowMin.x + availW - padX,
                pg.total_rounded, pg.total_exact,
                pg.has_inline_metric, pg.inline_metric);

            const ImVec2 labelSize = uiFont
                ? uiFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, pg.label.c_str())
                : ImGui::CalcTextSize(pg.label.c_str());
            const ImVec4 labelClip(xLeft, rowMin.y, std::max(xLeft, xRight - 4.0f), rowMin.y + rowH);
            dl->AddText(uiFont, fontSize, ImVec2(xLeft, midY - labelSize.y * 0.5f),
                        ImGui::GetColorU32(pal.textPrimary),
                        pg.label.c_str(), nullptr, 0.0f, &labelClip);

            if (isOpen) {
                for (size_t k = 0; k < pg.child_indices.size(); ++k) {
                    const size_t ci = pg.child_indices[k];
                    const bool isLast = (k + 1 == pg.child_indices.size());
                    drawLeafRow(groups[ci], static_cast<int>(ci), true, isLast, chevronCenterX);
                }
            }

            ImGui::PopID();
        }
    } else {
        for (size_t ri = 0; ri < groups.size(); ++ri) {
            drawLeafRow(groups[ri], static_cast<int>(ri), false, false, 0.0f);
        }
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

                // Draw configured columns right-to-left
                float xRight = rowMin.x + availW - padX;
                for (size_t ci = colCount; ci-- > 0;) {
                    if (ci >= row.cells.size()) continue;
                    const NodeListMetricCell& cell = row.cells[ci];
                    if (cell.is_param) {
                        if (!cell.has_value || cell.display_text.empty()) {
                            const char* dash = "-";
                            const ImVec2 sz = mathFont
                                ? mathFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, dash)
                                : ImGui::CalcTextSize(dash);
                            xRight -= sz.x;
                            dl->AddText(mathFont, fontSize, ImVec2(xRight, midY - sz.y * 0.5f),
                                        ImGui::GetColorU32(pal.textMuted), dash);
                            xRight -= 10.0f;
                        } else {
                            const ImTextureID optTex = (!cell.option_set.empty() && !cell.option_key.empty())
                                ? IconCache::instance().getOptionIconIfReady(
                                      m_iconPackageId, cell.option_set, cell.option_key)
                                : 0;
                            ImVec4 pillColor = pal.accent;
                            const bool hasCustomColor = !cell.badge_color.empty() &&
                                ui_icons::parseHexColor(cell.badge_color, pillColor);
                            if (hasCustomColor || optTex != 0) {
                                const float badgeFontSz = std::max(10.0f, fontSize - 1.5f);
                                const float optIconSz = (optTex != 0) ? 12.0f : 0.0f;
                                const ImVec2 tSz = uiFont
                                    ? uiFont->CalcTextSizeA(badgeFontSz, FLT_MAX, 0.0f, cell.display_text.c_str())
                                    : ImGui::CalcTextSize(cell.display_text.c_str());
                                const float padPillX = 4.0f;
                                const float iconGap = (optTex != 0) ? 3.0f : 0.0f;
                                const float pillW = padPillX * 2.0f + optIconSz + iconGap + tSz.x;
                                const float pillH = std::min(rowH - 4.0f, std::max(tSz.y + 3.0f, optIconSz + 2.0f));
                                xRight -= pillW;
                                const ImVec2 pMin(xRight, midY - pillH * 0.5f);
                                const ImVec2 pMax(xRight + pillW, midY + pillH * 0.5f);
                                const ImVec4 fillCol = hasCustomColor
                                    ? ImVec4(pillColor.x, pillColor.y, pillColor.z, 0.20f)
                                    : ImVec4(pal.frameBg.x, pal.frameBg.y, pal.frameBg.z, 0.85f);
                                const ImVec4 borderCol = hasCustomColor
                                    ? ImVec4(pillColor.x, pillColor.y, pillColor.z, 0.65f)
                                    : pal.border;
                                dl->AddRectFilled(pMin, pMax, ImGui::GetColorU32(fillCol), 3.0f);
                                dl->AddRect(pMin, pMax, ImGui::GetColorU32(borderCol), 3.0f, 0, 1.0f);
                                float cx = pMin.x + padPillX;
                                if (optTex != 0) {
                                    const float iy = midY - optIconSz * 0.5f;
                                    dl->AddImage(optTex, ImVec2(cx, iy), ImVec2(cx + optIconSz, iy + optIconSz));
                                    cx += optIconSz + iconGap;
                                }
                                dl->AddText(uiFont, badgeFontSz, ImVec2(cx, midY - tSz.y * 0.5f),
                                            ImGui::GetColorU32(pal.textPrimary), cell.display_text.c_str());
                                xRight -= 8.0f;
                            } else {
                                const ImVec4 textCol = (ci == colCount - 1) ? pal.textPrimary : pal.textMuted;
                                const ImVec2 sz = uiFont
                                    ? uiFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, cell.display_text.c_str())
                                    : ImGui::CalcTextSize(cell.display_text.c_str());
                                xRight -= sz.x;
                                dl->AddText(uiFont, fontSize, ImVec2(xRight, midY - sz.y * 0.5f),
                                            ImGui::GetColorU32(textCol), cell.display_text.c_str());
                                xRight -= 10.0f;
                            }
                        }
                        continue;
                    }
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
    const std::vector<uint64_t> expandedSel =
        collectExpandedSelectedNodeIds(/*recipeOnlyForSubgraphs=*/false);
    const size_t selCount = expandedSel.size();
    const bool inSubgraph = (m_activeSubgraphId != kRootSubgraphId) &&
                            (m_graph->getSubgraph(m_activeSubgraphId) != nullptr);

    ImGui::PushID(idPrefix);
    auto scopeBtn = [&](const char* label, TotalsScope target, bool disabled, bool highlightHint,
                        const char* disabledTip, const char* enabledTip) {
        const bool active = (!disabled && m_totalsScope == target) ||
                            (target == TotalsScope::Project && !inSubgraph && m_totalsScope == TotalsScope::Subgraph);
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
            if (disabledTip && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
                ImGui::SetTooltip("%s", disabledTip);
            }
        } else if (enabledTip && ImGui::IsItemHovered()) {
            ImGui::SetTooltip("%s", enabledTip);
        }
    };

    scopeBtn("Project##sc_proj", TotalsScope::Project, /*disabled=*/false, /*highlightHint=*/false,
             nullptr, "Totals across the entire project");
    ImGui::SameLine(0.0f, 4.0f);
    std::string sgEnabledTip;
    if (inSubgraph) {
        const Subgraph* sg = m_graph->getSubgraph(m_activeSubgraphId);
        sgEnabledTip = "Totals for subgraph '" +
                       ((sg && !sg->name.empty()) ? sg->name : ("Subgraph " + std::to_string(m_activeSubgraphId))) + "'";
    }
    scopeBtn("Subgraph##sc_sub", TotalsScope::Subgraph, /*disabled=*/!inSubgraph,
             /*highlightHint=*/(inSubgraph && m_totalsScope == TotalsScope::Project),
             "Step into a subgraph to view subgraph totals",
             inSubgraph ? sgEnabledTip.c_str() : nullptr);
    ImGui::SameLine(0.0f, 4.0f);
    char selLabel[64];
    std::snprintf(selLabel, sizeof(selLabel), "Selection (%zu)##sc_sel", selCount);
    scopeBtn(selLabel, TotalsScope::Selection, /*disabled=*/false,
             /*highlightHint=*/(m_totalsScope == TotalsScope::Project && selCount > 0),
             nullptr, "Totals across selected nodes and subgraphs");

    if (m_totalsScope == TotalsScope::Selection && selCount == 0) {
        ImGui::TextDisabled(m_selectedSubgraphIds.empty()
            ? "No nodes selected."
            : "Selected subgraph is empty.");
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
    size_t visibleCount = 0;
    for (size_t i = 0; i < count; ++i) {
        const gamedata::PanelSectionDef& secDef = sectionDefs[i];
        const EvaluatedPanelSection& evalSec = evaluated.sections[i];
        if (!evalSec.visible) {
            continue;
        }
        ++visibleCount;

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
    if (visibleCount == 0) {
        ImGui::TextDisabled("No visible sections.");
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
    const auto& gd = m_graph->getGameData();
    const auto& globals = m_graph->getResolvedGlobals();
    bool hasScopedBlocks = false;
    for (const auto& sec : panel.sections) {
        if (sec.kind != gamedata::PanelBlockKind::GlobalsGroup &&
            gamedata::evaluatePanelVisibility(gd, sec.visible_if, globals)) {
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

    // Virtual Resource Source (Import) / Sink (Export) Inspector branch (ADD-10)
    if (node->isVirtualTerminal()) {
        const bool isSource = (node->kind == NodeKind::ResourceSource);
        const Resource* res = gameData.findResource(node->virtual_resource_key);
        const float headerIconSize = std::max(24.0f, ImGui::GetFontSize() * 1.45f);
        if (res) {
            ImGui::Image(IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                         ImVec2(headerIconSize, headerIconSize));
            ImGui::SameLine();
        }

        const float muteBtnSize = std::max(20.0f, ImGui::GetFrameHeight());
        const float headerTextWidth = std::max(60.0f, ImGui::GetContentRegionAvail().x - muteBtnSize - ImGui::GetStyle().ItemSpacing.x);
        ImGui::BeginGroup();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + headerTextWidth);
        ImGui::TextUnformatted(node->name.c_str());
        ImGui::PopTextWrapPos();
        drawStatusPill(isSource ? "IMPORT" : "EXPORT",
                       isSource ? pal.terminalSourceAccent : pal.terminalSinkAccent);
        ImGui::SameLine(0.0f, 4.0f);
        const std::optional<uint64_t> termMutingAnc =
            (node->subgraph_id != kRootSubgraphId)
                ? m_graph->getEffectiveMutingAncestor(node->subgraph_id)
                : std::nullopt;
        if (node->muted) {
            drawStatusPill("MUTED", pal.statusMuted);
        } else if (termMutingAnc.has_value()) {
            drawStatusPill("MUTED (PARENT)", pal.statusMuted);
        } else if (node->is_unresolved) {
            drawStatusPill("UNRESOLVED", pal.statusError);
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
                "##term_header_mute_btn", node->muted, muteBtnSize,
                ImGui::GetColorU32(pal.statusWarning), ImGui::GetColorU32(pal.textMuted))) {
            executeCommand(std::make_unique<ToggleNodeMutedCommand>(node->id, node->muted, !node->muted));
            node = m_graph->getNode(nodeId);
            if (!node) {
                ImGui::PopID();
                return;
            }
        }
        if (ImGui::IsItemHovered()) {
            ImGui::SetTooltip(node->muted ? "Unmute Terminal (M)" : "Mute Terminal (M)");
        }

        ImGui::Separator();

        ImGui::TextDisabled("Type:");
        ImGui::SameLine();
        ImGui::TextUnformatted(isSource ? "Resource Import (Virtual Source)" : "Resource Export (Virtual Sink)");

        ImGui::TextDisabled("Resource:");
        ImGui::SameLine();
        ImGui::TextUnformatted(res ? res->name.c_str() : node->virtual_resource_key.c_str());

        bool mutedVal = node->muted;
        if (ImGui::Checkbox("Muted (M)##term_muted", &mutedVal) && mutedVal != node->muted) {
            executeCommand(std::make_unique<ToggleNodeMutedCommand>(node->id, node->muted, mutedVal));
            node = m_graph->getNode(nodeId);
            if (!node) {
                ImGui::PopID();
                return;
            }
        }
        if (const auto mutingAnc = (node->subgraph_id != kRootSubgraphId)
                ? m_graph->getEffectiveMutingAncestor(node->subgraph_id)
                : std::nullopt;
            mutingAnc.has_value()) {
            const Subgraph* ancSg = m_graph->getSubgraph(*mutingAnc);
            const std::string ancName = (ancSg && !ancSg->name.empty())
                ? ancSg->name
                : ("Subgraph " + std::to_string(*mutingAnc));
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(pal.statusMuted, "Effectively muted by parent subgraph '%s'", ancName.c_str());
            ImGui::PopTextWrapPos();
            std::string goLbl = "Go to '" + ancName + "'##term_go_muting_anc";
            if (ImGui::SmallButton(goLbl.c_str())) {
                focusSubgraph(*mutingAnc, /*zoomToFit=*/false);
            }
        }

        if (node->subgraph_id != kRootSubgraphId) {
            bool localOnlyVal = node->local_only;
            if (ImGui::Checkbox("Local only (hide from subgraph card)##term_local_only", &localOnlyVal) &&
                localOnlyVal != node->local_only) {
                executeCommand(std::make_unique<SetNodeLocalOnlyCommand>(node->id, node->local_only, localOnlyVal));
                node = m_graph->getNode(nodeId);
                if (!node) {
                    ImGui::PopID();
                    return;
                }
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip(
                    "When unchecked, connected virtual terminals appear as replaceable input/output stub pins\n"
                    "on parent Subgraph Cards. Check to keep strictly internal (e.g. local water or byproduct void).");
            }
            if (const Subgraph* curSg = m_graph->getSubgraph(node->subgraph_id)) {
                if (ImGui::SmallButton("Move to Parent (External Portal)##term_move_parent")) {
                    const uint64_t parentTarget = curSg->parent_id;
                    moveItemsToSubgraph(parentTarget, {node->id}, {});
                    ImGui::PopID();
                    return;
                }
            }
        }

        if (node->is_unresolved) {
            ImGui::Spacing();
            ImGui::PushTextWrapPos(0.0f);
            ImGui::TextColored(pal.statusError,
                               "Unresolved resource key '%s' (not found in loaded game data).",
                               node->virtual_resource_key.c_str());
            ImGui::PopTextWrapPos();
        }

        const auto& portIds = isSource ? node->output_ports : node->input_ports;
        const uint64_t termPortId = portIds.empty() ? static_cast<uint64_t>(-1) : portIds.front();
        Port* port = (termPortId == static_cast<uint64_t>(-1)) ? nullptr : m_graph->getPort(termPortId);
        if (port) {
            ImGui::Spacing();
            const std::string rateSuffix = m_graph->formatResourceRateSuffix(port->resource_key);
            if (rateSuffix.empty()) {
                ImGui::TextDisabled("Rate Constraint:");
            } else {
                ImGui::TextDisabled("Rate Constraint (%s):", rateSuffix.c_str());
            }

            const std::string editExpr = m_graph->getPortConstraintEditExpr(port->id);
            const auto siSpec = resourceSiUnitSpec(gameData, port->resource_key);
            MathInputConfig mcfg;
            mcfg.label = "##inspector_term_rate";
            mcfg.width = -FLT_MIN;
            mcfg.stored_formula = port->constraint_expr;
            mcfg.edit_formula = editExpr;
            mcfg.display_value_text = (port->user_constraint >= 0.0)
                ? formatResourceValueWithUnit(*m_graph, port->resource_key, port->user_constraint)
                : std::string{};
            mcfg.stored_error = port->constraint_expr_error;
            mcfg.placeholder = isSource ? "Unlimited Supply" : "Passive Sink";
            mcfg.preview_unit_suffix = rateSuffix;
            mcfg.eval_options.si_unit = siSpec;
            mcfg.eval_options.allow_negative = false;
            mcfg.display_precision = m_graph->getDisplayPrecision();
            mcfg.allow_empty = true;
            mcfg.show_inline_preview = true;

            MathInputResult mres = drawMathInput(m_inspectorMachineMathSession, mcfg);
            if (mres.hovered && !mres.tooltip_addition.empty()) {
                ImGui::SetTooltip("%s", mres.tooltip_addition.c_str());
            }
            if (mres.committed && mres.valid && mres.current_text != editExpr) {
                executeCommand(std::make_unique<SetPortConstraintCommand>(
                    port->id, port->constraint_expr, port->constraint_expr_unit,
                    mres.current_text, m_graph->getRateUnit()));
                node = m_graph->getNode(nodeId);
                port = m_graph->getPort(termPortId);
                if (!node || !port) {
                    ImGui::PopID();
                    return;
                }
            }

            const ConstraintMode resolvedMode = m_solver->getResolvedConstraintMode(port->id);
            const std::string autoLbl = (resolvedMode != ConstraintMode::AUTO)
                ? (std::string("Auto (") + constraintModeToString(resolvedMode) + ")")
                : "Auto";
            const std::string modePreview = (port->constraint_mode == ConstraintMode::AUTO)
                ? autoLbl
                : constraintModeToString(port->constraint_mode);
            ImGui::SetNextItemWidth(-FLT_MIN);
            if (ImGui::BeginCombo("##inspector_term_mode", modePreview.c_str())) {
                bool termModeChanged = false;
                auto modeItem = [&](const char* lbl, ConstraintMode mode) {
                    if (!port) return;
                    const bool sel = (port->constraint_mode == mode);
                    if (ImGui::Selectable(lbl, sel) && !sel) {
                        executeCommand(std::make_unique<SetPortConstraintModeCommand>(
                            port->id, port->constraint_mode, mode));
                        termModeChanged = true;
                        port = m_graph->getPort(termPortId);
                    }
                    if (sel) ImGui::SetItemDefaultFocus();
                };
                modeItem(autoLbl.c_str(), ConstraintMode::AUTO);
                modeItem("Limit (Cap)", ConstraintMode::LIMIT);
                modeItem("Target (Pull)", ConstraintMode::TARGET);
                modeItem("Push (Force Downstream)", ConstraintMode::PUSH);
                ImGui::EndCombo();
                if (termModeChanged) {
                    node = m_graph->getNode(nodeId);
                    port = m_graph->getPort(termPortId);
                    if (!node || !port) {
                        ImGui::PopID();
                        return;
                    }
                }
            }

            const bool hasAnyConstraint = !port->constraint_expr.empty() || port->constraint_mode != ConstraintMode::AUTO;
            ImGui::BeginDisabled(!hasAnyConstraint);
            if (ImGui::SmallButton("Clear Constraint##term_clear_btn")) {
                executeCommand(std::make_unique<SetPortConstraintCommand>(
                    port->id, port->constraint_expr, port->constraint_expr_unit,
                    "", m_graph->getRateUnit(), port->constraint_mode, ConstraintMode::AUTO));
                node = m_graph->getNode(nodeId);
                port = m_graph->getPort(termPortId);
                if (!node || !port) {
                    ImGui::PopID();
                    return;
                }
            }
            ImGui::EndDisabled();

            ImGui::Separator();
            const std::string actualStr = formatResourceValueWithUnit(*m_graph, port->resource_key, port->rate);
            ImGui::TextDisabled("Actual Flow:");
            ImGui::SameLine();
            {
                ScopedFont mf(FontRegistry::resolveMathFont());
                ImGui::TextUnformatted(actualStr.c_str());
            }

            const double sat = m_solver->getGoalSaturation(port->id);
            if (sat >= 0.0) {
                {
                    ScopedFont mf(FontRegistry::resolveMathFont());
                    if (m_solver->isGoalBottlenecked(port->id)) {
                        ImGui::TextColored(pal.statusBottleneck,
                                           "Saturation: %.1f%% (Bottlenecked)", sat * 100.0);
                    } else {
                        ImGui::TextColored(pal.statusOk, "Saturation: %.1f%%", sat * 100.0);
                    }
                }
                if (m_solver->isGoalBottlenecked(port->id)) {
                    const auto& causes = m_solver->getPortBottleneckCauses(port->id);
                    const std::string causeSummary = formatBottleneckCausesSummary(*m_graph, causes);
                    if (!causeSummary.empty()) {
                        ImGui::PushTextWrapPos(0.0f);
                        ImGui::TextColored(pal.glyphLimitActive, "%s", causeSummary.c_str());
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
                        ImGui::SmallButton("Go to Cause##term_insp_cause")) {
                        focusNode(primaryCauseNode, /*zoomToFit=*/false);
                    }
                }
            }
        }

        ImGui::PopID();
        return;
    }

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
    const std::optional<uint64_t> nodeMutingAnc =
        (node->subgraph_id != kRootSubgraphId)
            ? m_graph->getEffectiveMutingAncestor(node->subgraph_id)
            : std::nullopt;
    if (node->muted) {
        drawStatusPill("MUTED", pal.statusMuted);
    } else if (nodeMutingAnc.has_value()) {
        drawStatusPill("MUTED (PARENT)", pal.statusMuted);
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

    // 2. Recipe Row (plus Replace Recipe action, Decision M6)
    if (node->is_unresolved) {
        ImGui::PushStyleColor(ImGuiCol_Text, pal.statusError);
        if (!node->selected_recipe_key.empty()) {
            ImGui::TextWrapped("Missing recipe: %s", node->selected_recipe_key.c_str());
        }
        if (!node->machine_key.empty() && !gameData.findMachine(node->machine_key)) {
            ImGui::TextWrapped("Missing machine: %s", node->machine_key.c_str());
        }
        ImGui::PopStyleColor();
        if (ImGui::Button("Replace Recipe...##insp_replace_unresolved", ImVec2(-FLT_MIN, 0.0f))) {
            openReplaceRecipePicker(node->id);
        }
        ImGui::Spacing();
    } else if (rec) {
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
        ImGui::SameLine();
        if (ImGui::SmallButton("Replace...##insp_replace_recipe")) {
            openReplaceRecipePicker(node->id);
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
    if (const auto mutingAnc = (node->subgraph_id != kRootSubgraphId)
            ? m_graph->getEffectiveMutingAncestor(node->subgraph_id)
            : std::nullopt;
        mutingAnc.has_value()) {
        const Subgraph* ancSg = m_graph->getSubgraph(*mutingAnc);
        const std::string ancName = (ancSg && !ancSg->name.empty())
            ? ancSg->name
            : ("Subgraph " + std::to_string(*mutingAnc));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(pal.statusMuted, "Effectively muted by parent subgraph '%s'", ancName.c_str());
        ImGui::PopTextWrapPos();
        std::string goLbl = "Go to '" + ancName + "'##node_go_muting_anc";
        if (ImGui::SmallButton(goLbl.c_str())) {
            focusSubgraph(*mutingAnc, /*zoomToFit=*/false);
        }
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
            bool modeChanged = false;
            auto modeItem = [&](const char* lbl, ConstraintMode mode, bool disabled) {
                if (!node) return;
                const bool sel = (node->machine_constraint_mode == mode);
                ImGui::BeginDisabled(disabled);
                if (ImGui::Selectable(lbl, sel) && !sel) {
                    executeCommand(std::make_unique<SetNodeMachineConstraintCommand>(
                        node->id, node->machine_constraint_expr, node->machine_constraint_expr,
                        node->machine_constraint_mode, mode));
                    modeChanged = true;
                    node = m_graph->getNode(nodeId);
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
            modeItem("Push (Force Downstream)", ConstraintMode::PUSH, !node || node->machine_constraint < 0.0);
            ImGui::EndCombo();
            if (modeChanged) {
                node = m_graph->getNode(nodeId);
                if (!node) {
                    ImGui::PopID();
                    return;
                }
                nodeEval = m_graph->getNodeEval(nodeId);
                nodeMetrics = m_solver->getNodeMetrics(nodeId);
            }
        }
        const double sat = m_solver->getNodeGoalSaturation(node->id);
        if (sat >= 0.0) {
            {
                ScopedFont mf(FontRegistry::resolveMathFont());
                if (m_solver->isNodeGoalBottlenecked(node->id)) {
                    ImGui::TextColored(pal.statusBottleneck,
                                       "Saturation: %.1f%% (Bottlenecked)", sat * 100.0);
                } else {
                    ImGui::TextColored(pal.statusOk,
                                       "Saturation: %.1f%%", sat * 100.0);
                }
            }
            if (m_solver->isNodeGoalBottlenecked(node->id)) {
                const auto& causes = m_solver->getNodeBottleneckCauses(node->id);
                const std::string causeSummary = formatBottleneckCausesSummary(*m_graph, causes);
                if (!causeSummary.empty()) {
                    ImGui::PushTextWrapPos(0.0f);
                    ImGui::TextColored(pal.glyphLimitActive, "%s", causeSummary.c_str());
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
                    ImGui::SmallButton("Go to Cause##node_insp_cause")) {
                    focusNode(primaryCauseNode, /*zoomToFit=*/false);
                }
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

void FactoryNodeEditor::drawBulkEditControls(
    const SharedInspectorData& shared,
    const char* idPrefix,
    bool showInnerMuteToggle) {
    const auto& gameData = m_graph->getGameData();
    const float fontSize = ImGui::GetFontSize();

    ImGui::PushID(idPrefix);

    if (shared.valid_node_ids.empty()) {
        ImGui::TextDisabled("No recipe nodes to bulk-edit.");
        ImGui::PopID();
        return;
    }

    // Snapshot IDs because executing a command can invalidate cached SharedInspectorData references.
    const std::vector<uint64_t> targetIds = shared.valid_node_ids;

    if (showInnerMuteToggle) {
        bool anyInnerUnmuted = false;
        for (uint64_t nid : targetIds) {
            if (const Node* n = m_graph->getNode(nid); n && !n->muted) {
                anyInnerUnmuted = true;
                break;
            }
        }
        const char* muteBtnLabel = anyInnerUnmuted
            ? "Mute All Inner Nodes##inner_bulk_mute"
            : "Unmute All Inner Nodes##inner_bulk_mute";
        if (ImGui::SmallButton(muteBtnLabel)) {
            const bool targetMuted = anyInnerUnmuted;
            auto cmd = std::make_unique<CompositeCommand>(
                targetMuted ? "Mute Inner Nodes" : "Unmute Inner Nodes",
                CommandFlags{true, false});
            for (uint64_t nid : targetIds) {
                if (const Node* n = m_graph->getNode(nid); n && n->muted != targetMuted) {
                    cmd->addCommand(std::make_unique<ToggleNodeMutedCommand>(nid, n->muted, targetMuted));
                }
            }
            if (!cmd->isEmpty()) {
                executeCommand(std::move(cmd));
            }
            ImGui::PopID();
            return;
        }
        ImGui::Spacing();
    }

    // 1. Common Machine Selector (when all target nodes share >= 1 compatible visible machine)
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
            bool machineChanged = false;
            while (clipper.Step() && !machineChanged) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    const Machine& mach = *machines[static_cast<size_t>(i)];
                    const bool isSel = shared.machine_is_uniform && (shared.uniform_machine_key == mach.id);
                    ImGui::PushID(mach.id.c_str());
                    ImGui::Image(
                        IconCache::instance().getMachineIcon(m_iconPackageId, mach),
                        ImVec2(fontSize, fontSize));
                    ImGui::SameLine();
                    if (ImGui::Selectable(mach.name.c_str(), isSel)) {
                        if (auto cmd = buildBulkChangeMachineCommand(*m_graph, targetIds, mach.id)) {
                            executeCommand(std::move(cmd));
                            machineChanged = true;
                        }
                    }
                    if (ImGui::IsItemHovered()) {
                        ImGui::SetTooltip("Speed: %.2fx", mach.speed);
                    }
                    if (isSel) ImGui::SetItemDefaultFocus();
                    ImGui::PopID();
                    if (machineChanged) break;
                }
            }
            ImGui::EndCombo();
            if (machineChanged) {
                ImGui::PopID();
                return;
            }
        }
        ImGui::Spacing();
    }

    // 2. Shared Parameters (grouped by ui.group)
    if (shared.shared_params.empty()) {
        ImGui::TextDisabled("No shared editable parameters across nodes.");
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

void FactoryNodeEditor::drawSubgraphInspectorSection(uint64_t subgraphId) {
    const Subgraph* sg = m_graph->getSubgraph(subgraphId);
    if (!sg) {
        ImGui::TextDisabled("Subgraph not found.");
        return;
    }

    ensureCanvasViewFresh();
    const SubgraphCardView* card = findCachedSubgraphCardView(subgraphId);
    const auto& gameData = m_graph->getGameData();
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const float fontSize = ImGui::GetFontSize();

    ImGui::PushID("##props_subgraph");

    // 1. Header: Resolved Icon + Editable Name + Status Pill + Quick Mute Toggle
    const float headerIconSize = std::max(24.0f, fontSize * 1.45f);
    const ImVec4 accentCol = theme::resolveSubgraphAccentColor(pal, sg->accent_color);
    bool drewTextureIcon = false;
    if (card && card->resolved_icon_kind == SubgraphIconKind::Resource && !card->resolved_icon_id.empty()) {
        if (const Resource* res = gameData.findResource(card->resolved_icon_id)) {
            ImGui::Image(IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                         ImVec2(headerIconSize, headerIconSize));
            drewTextureIcon = true;
        }
    } else if (card && card->resolved_icon_kind == SubgraphIconKind::Machine && !card->resolved_icon_id.empty()) {
        if (const Machine* mach = gameData.findMachine(card->resolved_icon_id)) {
            ImGui::Image(IconCache::instance().getMachineIcon(m_iconPackageId, *mach),
                         ImVec2(headerIconSize, headerIconSize));
            drewTextureIcon = true;
        }
    }
    if (!drewTextureIcon) {
        const ImVec2 iconPos = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(headerIconSize, headerIconSize));
        ui_icons::drawSubgraphGlyph(
            ImGui::GetWindowDrawList(),
            ImVec2(iconPos.x + headerIconSize * 0.5f, iconPos.y + headerIconSize * 0.5f),
            headerIconSize * 0.78f,
            ImGui::GetColorU32(accentCol));
    }
    ImGui::SameLine();

    const float muteBtnSize = std::max(20.0f, ImGui::GetFrameHeight());
    const float nameInputW = std::max(80.0f, ImGui::GetContentRegionAvail().x - muteBtnSize - ImGui::GetStyle().ItemSpacing.x);

    if (m_inspectedSubgraphNameId != sg->id) {
        m_inspectedSubgraphNameId = sg->id;
        std::snprintf(m_inspectedSubgraphNameBuf, sizeof(m_inspectedSubgraphNameBuf), "%s", sg->name.c_str());
    }

    ImGui::BeginGroup();
    if (m_focusSubgraphNameInputNextFrame) {
        ImGui::SetKeyboardFocusHere();
        m_focusSubgraphNameInputNextFrame = false;
    }
    ImGui::SetNextItemWidth(nameInputW);
    const bool nameEnter = ImGui::InputText(
        "##sg_insp_name",
        m_inspectedSubgraphNameBuf,
        sizeof(m_inspectedSubgraphNameBuf),
        ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_AutoSelectAll);
    const bool nameActive = ImGui::IsItemActive();
    const bool nameDeactivated = ImGui::IsItemDeactivatedAfterEdit();
    if (!nameActive && !nameEnter && !nameDeactivated && sg->name != m_inspectedSubgraphNameBuf) {
        std::snprintf(m_inspectedSubgraphNameBuf, sizeof(m_inspectedSubgraphNameBuf), "%s", sg->name.c_str());
    }
    if (nameEnter || nameDeactivated) {
        std::string trimmed(m_inspectedSubgraphNameBuf);
        const size_t first = trimmed.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) {
            trimmed.clear();
        } else {
            const size_t last = trimmed.find_last_not_of(" \t\r\n");
            trimmed = trimmed.substr(first, last - first + 1);
        }
        if (!trimmed.empty() && trimmed != sg->name) {
            executeCommand(std::make_unique<RenameSubgraphCommand>(sg->id, sg->name, std::move(trimmed)));
            sg = m_graph->getSubgraph(subgraphId);
            if (!sg) {
                ImGui::EndGroup();
                ImGui::PopID();
                return;
            }
            ensureCanvasViewFresh();
            card = findCachedSubgraphCardView(subgraphId);
        } else {
            std::snprintf(m_inspectedSubgraphNameBuf, sizeof(m_inspectedSubgraphNameBuf), "%s", sg->name.c_str());
        }
    }

    // Status pill
    const SubgraphHealth health = card ? card->health : SubgraphHealth::Ok;
    if (sg->muted) {
        drawStatusPill("MUTED", pal.statusMuted);
    } else if (m_graph->isSubgraphEffectivelyMuted(sg->id)) {
        drawStatusPill("MUTED (PARENT)", pal.statusMuted);
    } else if (health == SubgraphHealth::Error) {
        drawStatusPill("ERROR", pal.statusError);
    } else if (health == SubgraphHealth::Bottleneck) {
        drawStatusPill("BOTTLENECK", pal.statusBottleneck);
    } else if (health == SubgraphHealth::Warning) {
        drawStatusPill("WARNING", pal.statusWarning);
    } else if (health == SubgraphHealth::Muted) {
        drawStatusPill("ALL MUTED", pal.statusMuted);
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
            "##sg_header_mute_btn",
            sg->muted,
            muteBtnSize,
            ImGui::GetColorU32(pal.statusWarning),
            ImGui::GetColorU32(pal.textMuted))) {
        executeCommand(std::make_unique<ToggleSubgraphMutedCommand>(sg->id, sg->muted, !sg->muted));
        ImGui::PopID();
        return;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip(sg->muted ? "Unmute Subgraph (M)" : "Mute Subgraph (M)");
    }

    if (const auto parentMutingAnc = (sg->parent_id != kRootSubgraphId)
            ? m_graph->getEffectiveMutingAncestor(sg->parent_id)
            : std::nullopt;
        parentMutingAnc.has_value()) {
        const Subgraph* ancSg = m_graph->getSubgraph(*parentMutingAnc);
        const std::string ancName = (ancSg && !ancSg->name.empty())
            ? ancSg->name
            : ("Subgraph " + std::to_string(*parentMutingAnc));
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(pal.statusMuted, "Effectively muted by parent subgraph '%s'", ancName.c_str());
        ImGui::PopTextWrapPos();
        std::string goLbl = "Go to '" + ancName + "'##sg_go_muting_anc";
        if (ImGui::SmallButton(goLbl.c_str())) {
            focusSubgraph(*parentMutingAnc, /*zoomToFit=*/false);
            ImGui::PopID();
            return;
        }
    }

    // Quick actions row
    if (ImGui::SmallButton("Step Into (E)##sg_step_in")) {
        enterSubgraph(sg->id, /*recordHistory=*/true);
        ImGui::PopID();
        return;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Ungroup (Ctrl+Shift+G)##sg_ungroup")) {
        selectCanvasItems({}, {sg->id}, /*append=*/false);
        ungroupSelectedSubgraphs();
        ImGui::PopID();
        return;
    }

    ImGui::Separator();

    // 2. Appearance & Boundary Options (collapsible, default closed)
    if (ImGui::CollapsingHeader("Appearance & Boundary###sg_appearance", ImGuiTreeNodeFlags_None)) {
        // Accent Color swatches (8 theme-safe presets + Reset)
        ImGui::TextDisabled("Accent Color:");
        const auto& presets = theme::getSubgraphAccentPresets();
        const float swatchSz = std::max(18.0f, fontSize * 1.15f);
        for (size_t i = 0; i < presets.size(); ++i) {
            const auto& preset = presets[i];
            if (i > 0) ImGui::SameLine(0.0f, 4.0f);
            ImGui::PushID(static_cast<int>(i));
            const ImVec4 col = pal.isDark ? preset.darkColor : preset.lightColor;
            const bool isActive = (sg->accent_color == preset.key);
            if (isActive) {
                ImGui::PushStyleColor(ImGuiCol_Border, pal.textPrimary);
                ImGui::PushStyleVar(ImGuiStyleVar_FrameBorderSize, 2.0f);
            }
            if (ImGui::ColorButton("##sg_swatch", col,
                                   ImGuiColorEditFlags_NoAlpha | ImGuiColorEditFlags_NoTooltip,
                                   ImVec2(swatchSz, swatchSz))) {
                if (sg->accent_color != preset.key) {
                    executeCommand(SetSubgraphStyleCommand::accentColor(sg->id, sg->accent_color, preset.key));
                    sg = m_graph->getSubgraph(subgraphId);
                    if (!sg) {
                        if (isActive) {
                            ImGui::PopStyleVar();
                            ImGui::PopStyleColor();
                        }
                        ImGui::PopID();
                        ImGui::PopID();
                        return;
                    }
                }
            }
            if (isActive) {
                ImGui::PopStyleVar();
                ImGui::PopStyleColor();
            }
            if (ImGui::IsItemHovered()) {
                ImGui::SetTooltip("%s", preset.label);
            }
            ImGui::PopID();
        }
        if (!sg->accent_color.empty()) {
            ImGui::SameLine(0.0f, 6.0f);
            if (ImGui::SmallButton("Reset##sg_accent_reset")) {
                executeCommand(SetSubgraphStyleCommand::accentColor(sg->id, sg->accent_color, ""));
                sg = m_graph->getSubgraph(subgraphId);
                if (!sg) {
                    ImGui::PopID();
                    return;
                }
            }
        }

        ImGui::Spacing();

        // Icon Override (Auto + clipped Resource/Machine picker)
        ImGui::TextDisabled("Card Icon:");
        const bool isAuto = (sg->icon.kind == SubgraphIconKind::Auto);
        if (isAuto) {
            ImGui::PushStyleColor(ImGuiCol_Button, pal.accent);
            ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
        }
        if (ImGui::SmallButton("Auto##sg_icon_auto") && !isAuto) {
            executeCommand(SetSubgraphStyleCommand::icon(
                sg->id, sg->icon, SubgraphIconSpec{SubgraphIconKind::Auto, ""}));
            sg = m_graph->getSubgraph(subgraphId);
            if (!sg) {
                if (isAuto) ImGui::PopStyleColor(2);
                ImGui::PopID();
                return;
            }
        }
        if (isAuto) {
            ImGui::PopStyleColor(2);
        }
        ImGui::SameLine();
        std::string iconBtnLabel = "Choose Icon...##sg_pick_icon";
        if (sg->icon.kind == SubgraphIconKind::Resource) {
            iconBtnLabel = "Resource: " + getResourceDisplayName(gameData, sg->icon.id) + "##sg_pick_icon";
        } else if (sg->icon.kind == SubgraphIconKind::Machine) {
            const Machine* m = gameData.findMachine(sg->icon.id);
            iconBtnLabel = "Machine: " + (m && !m->name.empty() ? m->name : sg->icon.id) + "##sg_pick_icon";
        }
        if (ImGui::SmallButton(iconBtnLabel.c_str())) {
            m_subgraphIconSearchBuf[0] = '\0';
            m_subgraphIconPickerTab = (sg->icon.kind == SubgraphIconKind::Machine) ? 1 : 0;
            ImGui::OpenPopup("##sg_icon_picker_popup");
        }
        if (ImGui::BeginPopup("##sg_icon_picker_popup")) {
            auto tabBtn = [&](const char* lbl, int idx) {
                const bool active = (m_subgraphIconPickerTab == idx);
                if (active) {
                    ImGui::PushStyleColor(ImGuiCol_Button, pal.accent);
                    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
                }
                if (ImGui::SmallButton(lbl)) {
                    m_subgraphIconPickerTab = idx;
                }
                if (active) ImGui::PopStyleColor(2);
            };
            tabBtn("Resources##sg_ip_res", 0);
            ImGui::SameLine();
            tabBtn("Machines##sg_ip_mach", 1);
            ImGui::SameLine();
            if (ImGui::SmallButton("Auto##sg_ip_auto")) {
                executeCommand(SetSubgraphStyleCommand::icon(
                    sg->id, sg->icon, SubgraphIconSpec{SubgraphIconKind::Auto, ""}));
                ImGui::CloseCurrentPopup();
            }

            ImGui::SetNextItemWidth(240.0f);
            ImGui::InputTextWithHint("##sg_icon_search", "Filter...",
                                     m_subgraphIconSearchBuf, sizeof(m_subgraphIconSearchBuf));
            const std::string qLower = toLowerAsciiLocal(m_subgraphIconSearchBuf);
            ImGui::Separator();

            if (ImGui::BeginChild("##sg_icon_list", ImVec2(260.0f, 240.0f), false)) {
                if (m_subgraphIconPickerTab == 0) {
                    std::vector<const Resource*> matched;
                    matched.reserve(gameData.resources.size());
                    for (const Resource& res : gameData.resources) {
                        if (!qLower.empty()) {
                            const std::string hay = toLowerAsciiLocal(res.name + " " + res.id);
                            if (hay.find(qLower) == std::string::npos) continue;
                        }
                        matched.push_back(&res);
                    }
                    ImGuiListClipper clipper;
                    clipper.Begin(static_cast<int>(matched.size()));
                    while (clipper.Step()) {
                        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                            const Resource& res = *matched[static_cast<size_t>(i)];
                            const bool sel = (sg->icon.kind == SubgraphIconKind::Resource && sg->icon.id == res.id);
                            ImGui::PushID(res.id.c_str());
                            ImGui::Image(IconCache::instance().getResourceIcon(m_iconPackageId, res),
                                         ImVec2(fontSize, fontSize));
                            ImGui::SameLine();
                            const std::string& rName = res.name.empty() ? res.id : res.name;
                            if (ImGui::Selectable(rName.c_str(), sel)) {
                                executeCommand(SetSubgraphStyleCommand::icon(
                                    sg->id, sg->icon, SubgraphIconSpec{SubgraphIconKind::Resource, res.id}));
                                ImGui::CloseCurrentPopup();
                            }
                            ImGui::PopID();
                        }
                    }
                } else {
                    std::vector<const Machine*> matched;
                    matched.reserve(gameData.machines.size());
                    for (const Machine& mach : gameData.machines) {
                        if (!qLower.empty()) {
                            const std::string hay = toLowerAsciiLocal(mach.name + " " + mach.id);
                            if (hay.find(qLower) == std::string::npos) continue;
                        }
                        matched.push_back(&mach);
                    }
                    ImGuiListClipper clipper;
                    clipper.Begin(static_cast<int>(matched.size()));
                    while (clipper.Step()) {
                        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                            const Machine& mach = *matched[static_cast<size_t>(i)];
                            const bool sel = (sg->icon.kind == SubgraphIconKind::Machine && sg->icon.id == mach.id);
                            ImGui::PushID(mach.id.c_str());
                            ImGui::Image(IconCache::instance().getMachineIcon(m_iconPackageId, mach),
                                         ImVec2(fontSize, fontSize));
                            ImGui::SameLine();
                            const std::string& mName = mach.name.empty() ? mach.id : mach.name;
                            if (ImGui::Selectable(mName.c_str(), sel)) {
                                executeCommand(SetSubgraphStyleCommand::icon(
                                    sg->id, sg->icon, SubgraphIconSpec{SubgraphIconKind::Machine, mach.id}));
                                ImGui::CloseCurrentPopup();
                            }
                            ImGui::PopID();
                        }
                    }
                }
            }
            ImGui::EndChild();
            ImGui::EndPopup();

            sg = m_graph->getSubgraph(subgraphId);
            if (!sg) {
                ImGui::PopID();
                return;
            }
        }

        ImGui::Spacing();
        bool hideUnwired = sg->hide_unwired_pins;
        if (ImGui::Checkbox("Hide unwired pins##sg_hide_unwired", &hideUnwired) &&
            hideUnwired != sg->hide_unwired_pins) {
            executeCommand(SetSubgraphStyleCommand::hideUnwiredPins(sg->id, sg->hide_unwired_pins, hideUnwired));
            sg = m_graph->getSubgraph(subgraphId);
            if (!sg) {
                ImGui::PopID();
                return;
            }
            ensureCanvasViewFresh();
            card = findCachedSubgraphCardView(subgraphId);
        }
        if (card) {
            std::unordered_set<uint64_t> stubSet;
            for (const ProxyPinView& p : card->input_pins) {
                for (uint64_t tid : p.stub_terminal_ids) stubSet.insert(tid);
            }
            for (const ProxyPinView& p : card->output_pins) {
                for (uint64_t tid : p.stub_terminal_ids) stubSet.insert(tid);
            }
            if (!stubSet.empty()) {
                ImGui::Spacing();
                char promBtn[64];
                std::snprintf(promBtn, sizeof(promBtn), "Promote Terminals (%zu)##sg_insp_prom", stubSet.size());
                if (ImGui::SmallButton(promBtn)) {
                    promoteSubgraphStubTerminalsToParent(sg->id);
                    ImGui::PopID();
                    return;
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Move internal Import/Export terminals to the parent canvas, keeping wires and constraints");
                }
                ImGui::SameLine();
                char unplugBtn[64];
                std::snprintf(unplugBtn, sizeof(unplugBtn), "Unplug (%zu)##sg_insp_unplug", stubSet.size());
                if (ImGui::SmallButton(unplugBtn)) {
                    unplugSubgraphStubTerminals(sg->id);
                    ImGui::PopID();
                    return;
                }
                if (ImGui::IsItemHovered()) {
                    ImGui::SetTooltip("Remove internal Import/Export terminals to expose unwired recipe ports directly");
                }
            }
        }
        ImGui::Spacing();
    }

    // 3. Summary: recursive counts + totals metrics
    if (card) {
        const size_t totalNodes = card->total_recipe_nodes + card->total_virtual_terminals;
        {
            ScopedFont mf(FontRegistry::resolveMathFont());
            if (card->total_nested_subgraphs > 0) {
                ImGui::Text("%zu %s · %zu %s",
                            totalNodes, totalNodes == 1 ? "node" : "nodes",
                            card->total_nested_subgraphs, card->total_nested_subgraphs == 1 ? "subgraph" : "subgraphs");
            } else {
                ImGui::Text("%zu %s",
                            totalNodes, totalNodes == 1 ? "node" : "nodes");
            }
        }
        if (!card->summary_metrics.empty()) {
            drawMetricsSummaryBlock(card->summary_metrics, "##sg_insp_metrics");
        }
    }

    ImGui::Spacing();

    // 4. Boundary Ports (collapsible, default open)
    if (card && ImGui::CollapsingHeader("Boundary Ports###sg_boundary_ports", ImGuiTreeNodeFlags_DefaultOpen)) {
        if (card->input_pins.empty() && card->output_pins.empty()) {
            ImGui::TextDisabled("No boundary ports.");
        } else {
            bool mutated = false;
            auto drawPinGroup = [&](const char* groupLabel, const ImVec4& hdrCol,
                                    const std::vector<ProxyPinView>& pins) {
                if (pins.empty() || mutated) return;
                ImGui::PushStyleColor(ImGuiCol_Text, hdrCol);
                ImGui::Text("%s (%zu)", groupLabel, pins.size());
                ImGui::PopStyleColor();

                for (size_t pi = 0; pi < pins.size() && !mutated; ++pi) {
                    const ProxyPinView& pin = pins[pi];
                    ImGui::PushID(static_cast<int>(pi));
                    ImGui::PushID(pin.is_output ? "out" : "in");

                    const Resource* res = gameData.findResource(pin.resource_key);
                    const std::string resName = (res && !res->name.empty()) ? res->name : pin.resource_key;
                    if (res) {
                        ImGui::Image(IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                                     ImVec2(fontSize, fontSize));
                        ImGui::SameLine();
                    }
                    ImGui::TextUnformatted(resName.c_str());
                    ImGui::SameLine();
                    {
                        ScopedFont mf(FontRegistry::resolveMathFont());
                        const std::string rateStr = formatResourceDisplayRateWithUnit(
                            *m_graph, pin.resource_key, pin.wired_rate + pin.unwired_rate + pin.stub_rate);
                        ImGui::TextDisabled("%s", rateStr.c_str());
                        if (pin.excess_rate > 1e-4) {
                            ImGui::SameLine();
                            const std::string excStr = "+" + formatResourceValueWithUnit(
                                *m_graph, pin.resource_key, pin.excess_rate);
                            ImGui::TextColored(pal.statusWarning, "%s", excStr.c_str());
                        }
                    }

                    ImGui::Indent(12.0f);
                    for (uint64_t portId : pin.underlying_port_ids) {
                        if (mutated) break;
                        const Port* port = m_graph->getPort(portId);
                        const Node* owner = port ? m_graph->getNode(port->node_id) : nullptr;
                        if (!port || !owner) continue;

                        ImGui::PushID(static_cast<int>(portId));
                        std::string ownerLabel = owner->name.empty()
                            ? ("Node #" + std::to_string(owner->id))
                            : owner->name;
                        if (owner->subgraph_id != subgraphId && owner->subgraph_id != kRootSubgraphId) {
                            const std::string subPath = m_graph->formatSubgraphPath(owner->subgraph_id);
                            if (!subPath.empty()) {
                                ownerLabel = subPath + " / " + ownerLabel;
                            }
                        }
                        ImGui::TextDisabled("%s", ownerLabel.c_str());
                        ImGui::SameLine();
                        {
                            ScopedFont mf(FontRegistry::resolveMathFont());
                            const std::string pRate = formatResourceValueWithUnit(
                                *m_graph, port->resource_key, port->rate);
                            ImGui::TextUnformatted(pRate.c_str());
                        }
                        ImGui::SameLine();
                        if (ImGui::SmallButton("Go##bp_go")) {
                            const uint64_t targetNid = owner->id;
                            ImGui::PopID();
                            ImGui::Unindent(12.0f);
                            ImGui::PopID();
                            ImGui::PopID();
                            focusNode(targetNid, /*zoomToFit=*/false);
                            mutated = true;
                            break;
                        }

                        // Inline MathInput constraint + Mode selector
                        const std::string editExpr = m_graph->getPortConstraintEditExpr(port->id);
                        const std::string rateSuffix = m_graph->formatResourceRateSuffix(port->resource_key);
                        const float modeW = 86.0f;
                        const float inputW = std::max(70.0f, ImGui::GetContentRegionAvail().x - modeW - 4.0f);

                        MathInputConfig mcfg;
                        mcfg.label = "##bp_constraint";
                        mcfg.width = inputW;
                        mcfg.stored_formula = port->constraint_expr;
                        mcfg.edit_formula = editExpr;
                        mcfg.display_value_text = (port->user_constraint >= 0.0)
                            ? formatResourceValueWithUnit(*m_graph, port->resource_key, port->user_constraint)
                            : std::string{};
                        mcfg.stored_error = port->constraint_expr_error;
                        mcfg.placeholder = "Unconstrained";
                        mcfg.preview_unit_suffix = rateSuffix;
                        mcfg.eval_options.si_unit = resourceSiUnitSpec(gameData, port->resource_key);
                        mcfg.eval_options.allow_negative = false;
                        mcfg.display_precision = m_graph->getDisplayPrecision();
                        mcfg.allow_empty = true;
                        mcfg.show_inline_preview = true;

                        MathInputResult mres = drawMathInput(m_subgraphBoundaryPortMathSessions[port->id], mcfg);
                        if (mres.hovered && !mres.tooltip_addition.empty()) {
                            ImGui::SetTooltip("%s", mres.tooltip_addition.c_str());
                        }
                        if (mres.committed && mres.valid && mres.current_text != editExpr) {
                            executeCommand(std::make_unique<SetPortConstraintCommand>(
                                port->id, port->constraint_expr, port->constraint_expr_unit,
                                mres.current_text, m_graph->getRateUnit()));
                            mutated = true;
                        }

                        if (!mutated) {
                            ImGui::SameLine(0.0f, 4.0f);
                            const ConstraintMode resolvedMode = m_solver->getResolvedConstraintMode(port->id);
                            const std::string autoLbl = (resolvedMode != ConstraintMode::AUTO)
                                ? (std::string("Auto (") + constraintModeToString(resolvedMode) + ")")
                                : "Auto";
                            const std::string modePreview = (port->constraint_mode == ConstraintMode::AUTO)
                                ? "Auto"
                                : constraintModeToString(port->constraint_mode);
                            ImGui::SetNextItemWidth(modeW);
                            if (ImGui::BeginCombo("##bp_mode", modePreview.c_str())) {
                                auto modeOpt = [&](const char* lbl, ConstraintMode m) {
                                    const bool sel = (port->constraint_mode == m);
                                    if (ImGui::Selectable(lbl, sel) && !sel) {
                                        executeCommand(std::make_unique<SetPortConstraintModeCommand>(
                                            port->id, port->constraint_mode, m));
                                        mutated = true;
                                    }
                                    if (sel) ImGui::SetItemDefaultFocus();
                                };
                                modeOpt(autoLbl.c_str(), ConstraintMode::AUTO);
                                modeOpt("Limit", ConstraintMode::LIMIT);
                                modeOpt("Target", ConstraintMode::TARGET);
                                modeOpt("Push", ConstraintMode::PUSH);
                                ImGui::EndCombo();
                            }
                        }

                        ImGui::PopID();
                    }
                    ImGui::Unindent(12.0f);
                    ImGui::PopID();
                    ImGui::PopID();
                }
            };

            drawPinGroup("Inputs", pal.statusInfo, card->input_pins);
            if (!mutated && !card->input_pins.empty() && !card->output_pins.empty()) {
                ImGui::Spacing();
            }
            drawPinGroup("Outputs", pal.statusOk, card->output_pins);
            if (mutated) {
                ImGui::PopID();
                return;
            }
        }
        ImGui::Spacing();
    }

    // 5. Inner Nodes Bulk Edit (N) (collapsible, default closed, §8.1 / S15)
    {
        const size_t innerRecipeCount = card ? card->total_recipe_nodes : 0;
        char bulkHdr[96];
        std::snprintf(bulkHdr, sizeof(bulkHdr), "Inner Nodes Bulk Edit (%zu)###sg_inner_bulk_hdr",
                      innerRecipeCount);
        if (ImGui::CollapsingHeader(bulkHdr, ImGuiTreeNodeFlags_None)) {
            ensureSubgraphInnerBulkCacheFresh(subgraphId);
            drawBulkEditControls(m_cachedSubgraphInnerBulk, "##sg_inner_bulk", /*showInnerMuteToggle=*/true);
        }
    }

    ImGui::PopID();
}

void FactoryNodeEditor::drawPortalInspectorSection(uint64_t peerPortId) {
    ensureCanvasViewFresh();
    const BoundaryPortalView* portal = findCachedPortalView(peerPortId);
    if (!portal) {
        ImGui::TextDisabled("Boundary portal not found.");
        return;
    }

    const auto& gameData = m_graph->getGameData();
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const float fontSize = ImGui::GetFontSize();
    const Node* peerNode = m_graph->getNode(portal->peer_node_id);
    const Resource* res = gameData.findResource(portal->resource_key);

    ImGui::PushID("##props_portal");

    // Header: Portal direction glyph + Resource icon + Peer Name + Direction pill
    const float headerIconSize = std::max(22.0f, fontSize * 1.35f);
    {
        const ImVec2 gPos = ImGui::GetCursorScreenPos();
        ImGui::Dummy(ImVec2(headerIconSize, headerIconSize));
        ui_icons::drawPortalDirectionGlyph(
            ImGui::GetWindowDrawList(),
            ImVec2(gPos.x + headerIconSize * 0.5f, gPos.y + headerIconSize * 0.5f),
            headerIconSize * 0.72f,
            portal->is_incoming,
            ImGui::GetColorU32(portal->is_incoming ? pal.portalIncomingAccent : pal.portalOutgoingAccent));
    }
    ImGui::SameLine();
    if (res) {
        ImGui::Image(IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                     ImVec2(headerIconSize, headerIconSize));
        ImGui::SameLine();
    }

    ImGui::BeginGroup();
    const std::string peerName = (peerNode && !peerNode->name.empty())
        ? peerNode->name
        : portal->peer_label;
    ImGui::TextUnformatted(peerName.c_str());
    drawStatusPill(portal->is_incoming ? "INCOMING PORTAL" : "OUTGOING PORTAL",
                   portal->is_incoming ? pal.portalIncomingAccent : pal.portalOutgoingAccent);
    if (portal->peer_muted) {
        ImGui::SameLine(0.0f, 4.0f);
        drawStatusPill("PEER MUTED", pal.statusMuted);
    }
    ImGui::EndGroup();

    ImGui::Separator();

    // Full peer subgraph path
    const std::string peerPath = (portal->peer_subgraph_id == kRootSubgraphId)
        ? "Root"
        : ("Root / " + m_graph->formatSubgraphPath(portal->peer_subgraph_id, " / "));
    ImGui::TextDisabled("Peer Location:");
    ImGui::SameLine();
    ImGui::TextWrapped("%s", peerPath.c_str());

    ImGui::TextDisabled("Resource:");
    ImGui::SameLine();
    ImGui::TextUnformatted((res && !res->name.empty()) ? res->name.c_str() : portal->resource_key.c_str());

    ImGui::TextDisabled("Total Flow:");
    ImGui::SameLine();
    {
        ScopedFont mf(FontRegistry::resolveMathFont());
        const std::string rateStr = formatResourceDisplayRateWithUnit(
            *m_graph, portal->resource_key, portal->total_rate);
        ImGui::TextUnformatted(rateStr.c_str());
    }

    ImGui::Spacing();
    if (ImGui::Button("Go to Peer Node (E)##portal_go_peer", ImVec2(-FLT_MIN, 0.0f))) {
        const uint64_t targetNodeId = portal->peer_node_id;
        ImGui::PopID();
        focusNode(targetNodeId, /*zoomToFit=*/false);
        return;
    }
    const char* detachLbl = portal->is_incoming
        ? "Detach to Local Import##portal_detach_term"
        : "Detach to Local Export##portal_detach_term";
    if (ImGui::Button(detachLbl, ImVec2(-FLT_MIN, 0.0f))) {
        ImGui::PopID();
        detachPortalToVirtualTerminal(peerPortId);
        return;
    }
    if (ImGui::IsItemHovered()) {
        ImGui::SetTooltip("Replace this external boundary portal with a local Import/Export terminal at the same position");
    }

    ImGui::Spacing();
    ImGui::Separator();
    ImGui::TextDisabled("Crossing Wires (%zu):", portal->connection_ids.size());

    const std::vector<uint64_t> connIds = portal->connection_ids;
    for (uint64_t cid : connIds) {
        const Connection* conn = m_graph->getConnection(cid);
        if (!conn) continue;
        const uint64_t innerPortId = portal->is_incoming ? conn->to_port : conn->from_port;
        const Port* innerPort = m_graph->getPort(innerPortId);
        const Node* innerNode = innerPort ? m_graph->getNode(innerPort->node_id) : nullptr;
        if (!innerNode) continue;

        ImGui::PushID(static_cast<int>(cid));
        std::string innerLabel = innerNode->name.empty()
            ? ("Node #" + std::to_string(innerNode->id))
            : innerNode->name;
        if (innerNode->subgraph_id != m_activeSubgraphId && innerNode->subgraph_id != kRootSubgraphId) {
            const std::string pth = m_graph->formatSubgraphPath(innerNode->subgraph_id);
            if (!pth.empty()) {
                innerLabel = pth + " / " + innerLabel;
            }
        }
        ImGui::BulletText("%s", innerLabel.c_str());
        ImGui::SameLine();
        {
            ScopedFont mf(FontRegistry::resolveMathFont());
            const std::string cRate = formatResourceValueWithUnit(*m_graph, portal->resource_key, conn->rate);
            ImGui::TextDisabled("(%s)", cRate.c_str());
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Go##portal_wire_go")) {
            const uint64_t targetNid = innerNode->id;
            ImGui::PopID();
            ImGui::PopID();
            focusNode(targetNid, /*zoomToFit=*/false);
            return;
        }
        ImGui::SameLine();
        if (ImGui::SmallButton("Disconnect##portal_wire_del")) {
            const uint64_t fromP = conn->from_port;
            const uint64_t toP = conn->to_port;
            executeCommand(std::make_unique<RemoveConnectionCommand>(fromP, toP));
            ImGui::PopID();
            ImGui::PopID();
            return;
        }
        ImGui::PopID();
    }

    if (!connIds.empty()) {
        ImGui::Spacing();
        if (ImGui::SmallButton("Disconnect Portal (Del)##portal_disc_all")) {
            if (auto cmd = buildDisconnectPortalCommand(peerPortId)) {
                executeCommand(std::move(cmd));
            }
            ImGui::PopID();
            return;
        }
    }

    ImGui::PopID();
}

void FactoryNodeEditor::drawMultiNodeInspectorSection() {
    ensureSharedInspectorCacheFresh();
    const SharedInspectorData& shared = m_cachedSharedInspector;

    ImGui::PushID("##bulk_inspector");

    // 1. Header: summary + quick Mute All / Unmute All + Group (Ctrl+G)
    const size_t sgCount = m_selectedSubgraphIds.size();
    const size_t directNodeCount = m_selectedNodeIds.size();
    if (sgCount > 0) {
        const std::vector<uint64_t> allExpanded =
            collectExpandedSelectedNodeIds(/*recipeOnlyForSubgraphs=*/false);
        if (directNodeCount > 0) {
            ImGui::Text("%zu %s, %zu %s selected (%zu total %s)",
                        sgCount, sgCount == 1 ? "subgraph" : "subgraphs",
                        directNodeCount, directNodeCount == 1 ? "node" : "nodes",
                        allExpanded.size(), allExpanded.size() == 1 ? "node" : "nodes");
        } else {
            ImGui::Text("%zu %s selected (%zu total %s)",
                        sgCount, sgCount == 1 ? "subgraph" : "subgraphs",
                        allExpanded.size(), allExpanded.size() == 1 ? "node" : "nodes");
        }
    } else {
        {
            ScopedFont mf(FontRegistry::resolveMathFont());
            ImGui::Text("%zu", shared.valid_node_ids.size());
        }
        ImGui::SameLine();
        ImGui::TextUnformatted("nodes selected");
    }

    bool anyDirectUnmuted = false;
    for (uint64_t nid : m_selectedNodeIds) {
        if (const Node* n = m_graph->getNode(nid); n && !n->muted) {
            anyDirectUnmuted = true;
            break;
        }
    }
    if (!anyDirectUnmuted) {
        for (uint64_t sgId : m_selectedSubgraphIds) {
            if (const Subgraph* sg = m_graph->getSubgraph(sgId); sg && !sg->muted) {
                anyDirectUnmuted = true;
                break;
            }
        }
    }

    const char* muteLabel = anyDirectUnmuted ? "Mute All (M)##bulk_mute" : "Unmute All (M)##bulk_mute";
    if (ImGui::SmallButton(muteLabel)) {
        toggleMuteSelectedNodes();
        ImGui::PopID();
        return;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Group (Ctrl+G)##bulk_group")) {
        groupSelectedIntoSubgraph();
        ImGui::PopID();
        return;
    }

    ImGui::Separator();

    drawBulkEditControls(shared, "##bulk_controls", /*showInnerMuteToggle=*/false);

    ImGui::PopID();
}

void FactoryNodeEditor::drawInspectorPanel() {
    if (m_lastInspectedSelectionGen != m_selectionGen) {
        commitActiveParamEdit();
        m_paramMathSession.clear();
        m_inspectorMachineMathSession.clear();
        m_bulkParamMathSession.clear();
        m_subgraphBoundaryPortMathSessions.clear();
        m_lastInspectedSelectionGen = m_selectionGen;
    }

    pruneDeletedSelectionIds();

    const size_t nodeCount = m_selectedNodeIds.size();
    const size_t sgCount = m_selectedSubgraphIds.size();
    const size_t portalCount = m_selectedPortalIds.size();

    if (nodeCount == 0 && sgCount == 0 && portalCount == 0) {
        const auto& gameData = m_graph->getGameData();
        const theme::ThemePalette& pal = theme::getActiveThemePalette();
        ImGui::TextWrapped("Select one or more nodes or subgraphs to inspect or bulk-edit.");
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
            if (!m_graph->getSubgraphs().empty()) {
                rowText("Subgraphs", std::to_string(m_graph->getSubgraphs().size()), true);
            }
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
    } else if (sgCount == 1 && nodeCount == 0 && portalCount == 0) {
        drawSubgraphInspectorSection(m_selectedSubgraphIds[0]);
    } else if (portalCount == 1 && nodeCount == 0 && sgCount == 0) {
        drawPortalInspectorSection(m_selectedPortalIds[0]);
    } else if (nodeCount == 1 && sgCount == 0 && portalCount == 0) {
        drawNodePropertiesSection(m_selectedNodeIds[0]);
    } else if (nodeCount > 0 || sgCount > 0) {
        drawMultiNodeInspectorSection();
    } else {
        // Multiple boundary portals selected
        ImGui::Text("%zu boundary portals selected", portalCount);
        if (ImGui::SmallButton("Disconnect Selected Portals (Del)##multi_portal_disc")) {
            auto cmd = std::make_unique<CompositeCommand>("Disconnect Selected Portals");
            const std::vector<uint64_t> pIds = m_selectedPortalIds;
            for (uint64_t ppId : pIds) {
                if (auto sub = buildDisconnectPortalCommand(ppId)) {
                    cmd->addCommand(std::move(sub));
                }
            }
            if (!cmd->isEmpty()) {
                executeCommand(std::move(cmd));
            }
        }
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
            const std::string hay = toLowerAsciiLocal(p.tag + " " + p.subgraph_path + " " + p.subject + " " + p.message);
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
                                                       ImGuiSelectableFlags_AllowDoubleClick |
                                                       ImGuiSelectableFlags_AllowOverlap,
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
                if (!p.subgraph_path.empty()) {
                    ImGui::TextDisabled("%s / ", p.subgraph_path.c_str());
                    ImGui::SameLine(0.0f, 0.0f);
                }
                ImGui::TextUnformatted(p.subject.c_str());

                ImGui::TableNextColumn();
                uint64_t primaryCauseNodeId = static_cast<uint64_t>(-1);
                if (p.severity == ProblemSeverity::Bottleneck) {
                    for (const auto& cause : p.causes) {
                        if (cause.node_id != static_cast<uint64_t>(-1)) {
                            primaryCauseNodeId = cause.node_id;
                            break;
                        }
                    }
                }
                if (primaryCauseNodeId != static_cast<uint64_t>(-1)) {
                    const float btnW = ImGui::CalcTextSize("Go to Cause").x + ImGui::GetStyle().FramePadding.x * 2.0f + 4.0f;
                    const float availW = ImGui::GetContentRegionAvail().x;
                    const float textW = std::max(40.0f, availW - btnW - 6.0f);
                    const std::string truncMsg = truncateTextToWidth(p.message, textW);
                    ImGui::TextUnformatted(truncMsg.c_str());
                    if (ImGui::IsItemHovered() && truncMsg != p.message) {
                        ImGui::SetTooltip("%s", p.message.c_str());
                    }
                    ImGui::SameLine(0.0f, 6.0f);
                    const float rightX = ImGui::GetCursorPosX() + std::max(0.0f, ImGui::GetContentRegionAvail().x - btnW);
                    ImGui::SetCursorPosX(rightX);
                    if (ImGui::SmallButton("Go to Cause##prob_cause")) {
                        focusNode(primaryCauseNodeId, /*zoomToFit=*/false);
                    }
                } else {
                    ImGui::TextUnformatted(p.message.c_str());
                }

                ImGui::PopID();
            }
        }
        ImGui::EndTable();
    }
}

void FactoryNodeEditor::drawExplorerSubgraphBranch(
    const ExplorerSubgraphNode& branch,
    const std::unordered_set<uint64_t>& selectedNodes,
    const std::unordered_set<uint64_t>& selectedSubgraphs,
    int depth) {
    const theme::ThemePalette& pal = theme::getActiveThemePalette();
    const auto& gameData = m_graph->getGameData();
    const float fontSize = ImGui::GetFontSize();
    const float rowH = std::max(22.0f, fontSize + 6.0f);
    const float iconSize = std::max(14.0f, fontSize * 0.95f);
    ImFont* mathFont = FontRegistry::resolveMathFont();

    ImGui::PushID(static_cast<int>(branch.subgraph_id));

    const bool isRoot = (branch.subgraph_id == kRootSubgraphId);
    const bool isActiveScope = (branch.subgraph_id == m_activeSubgraphId);
    const bool isSelectedCard = (!isRoot && selectedSubgraphs.contains(branch.subgraph_id));

    if (m_cachedExplorerTree.query_active &&
        (isRoot || branch.has_matching_descendant || branch.direct_matches_query)) {
        ImGui::SetNextItemOpen(true, ImGuiCond_Always);
    }

    ImGuiTreeNodeFlags flags =
        ImGuiTreeNodeFlags_OpenOnArrow |
        ImGuiTreeNodeFlags_OpenOnDoubleClick |
        ImGuiTreeNodeFlags_SpanAvailWidth |
        ImGuiTreeNodeFlags_FramePadding;
    if (isRoot) {
        flags |= ImGuiTreeNodeFlags_DefaultOpen;
    }
    if (isSelectedCard || isActiveScope) {
        flags |= ImGuiTreeNodeFlags_Selected;
    }
    if (branch.child_subgraphs.empty() && branch.direct_nodes.empty()) {
        flags |= ImGuiTreeNodeFlags_Leaf;
    }

    if (isActiveScope && !isSelectedCard) {
        ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(pal.accent.x, pal.accent.y, pal.accent.z, 0.18f));
        ImGui::PushStyleColor(ImGuiCol_HeaderHovered, ImVec4(pal.accent.x, pal.accent.y, pal.accent.z, 0.28f));
    }

    const ImVec2 headerMin = ImGui::GetCursorScreenPos();
    const float headerAvailW = ImGui::GetContentRegionAvail().x;
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(4.0f, 2.0f));
    char treeId[48];
    std::snprintf(treeId, sizeof(treeId), "###exp_sg_%" PRIu64, branch.subgraph_id);
    const bool opened = ImGui::TreeNodeEx(treeId, flags);
    const ImVec2 headerMax = ImGui::GetItemRectMax();
    ImGui::PopStyleVar();

    if (isActiveScope && !isSelectedCard) {
        ImGui::PopStyleColor(2);
    }

    // Handle single-click (focus card / navigate to parent) and double-click (enter subgraph)
    if (ImGui::IsItemClicked(ImGuiMouseButton_Left) && !ImGui::IsItemToggledOpen()) {
        const bool dbl = ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
        if (isRoot) {
            if (m_activeSubgraphId != kRootSubgraphId) {
                enterSubgraph(kRootSubgraphId, /*recordHistory=*/true);
            }
        } else if (dbl) {
            enterSubgraph(branch.subgraph_id, /*recordHistory=*/true);
        } else {
            focusSubgraph(branch.subgraph_id, /*zoomToFit=*/false);
        }
    }

    if (ImGui::IsItemHovered()) {
        if (isRoot) {
            ImGui::SetTooltip("Root canvas (%zu %s)",
                              branch.total_node_count,
                              branch.total_node_count == 1 ? "node" : "nodes");
        } else {
            ImGui::SetTooltip("%s (%zu %s)\nClick to focus card · Double-click to step in",
                              branch.name.c_str(),
                              branch.total_node_count,
                              branch.total_node_count == 1 ? "node" : "nodes");
        }
    }

    // Custom draw subgraph row contents inside TreeNodeEx bounds
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const float hdrH = std::max(rowH, headerMax.y - headerMin.y);
        const float midY = headerMin.y + hdrH * 0.5f;
        float xCursor = headerMin.x + ImGui::GetFontSize() + ImGui::GetStyle().FramePadding.x * 2.0f + 2.0f;

        if (!isRoot) {
            const ImVec4 accentCol = theme::resolveSubgraphAccentColor(pal, branch.accent_color);
            // Accent dot
            const float accR = 3.0f;
            dl->AddCircleFilled(ImVec2(xCursor + accR, midY), accR, ImGui::GetColorU32(accentCol));
            xCursor += accR * 2.0f + 5.0f;

            // Subgraph icon (explicit Resource/Machine icon or vector subgraph glyph)
            bool drewIcon = false;
            if (branch.icon.kind == SubgraphIconKind::Resource && !branch.icon.id.empty()) {
                if (const Resource* res = gameData.findResource(branch.icon.id)) {
                    const float iy = midY - iconSize * 0.5f;
                    dl->AddImage(IconCache::instance().getResourceIcon(m_iconPackageId, *res),
                                 ImVec2(xCursor, iy), ImVec2(xCursor + iconSize, iy + iconSize));
                    drewIcon = true;
                }
            } else if (branch.icon.kind == SubgraphIconKind::Machine && !branch.icon.id.empty()) {
                if (const Machine* mach = gameData.findMachine(branch.icon.id)) {
                    const float iy = midY - iconSize * 0.5f;
                    dl->AddImage(IconCache::instance().getMachineIcon(m_iconPackageId, *mach),
                                 ImVec2(xCursor, iy), ImVec2(xCursor + iconSize, iy + iconSize));
                    drewIcon = true;
                }
            }
            if (!drewIcon) {
                ui_icons::drawSubgraphGlyph(
                    dl, ImVec2(xCursor + iconSize * 0.5f, midY), iconSize * 0.85f,
                    ImGui::GetColorU32(branch.effectively_muted ? pal.statusMuted : accentCol));
            }
            xCursor += iconSize + 6.0f;
        }

        // Right-aligned health dot + recursive node count
        const float dotRadius = 3.5f;
        const float dotCenterX = headerMin.x + headerAvailW - dotRadius - 6.0f;
        if (!isRoot) {
            ImVec4 dotCol = pal.statusOk;
            switch (branch.health) {
                case ExplorerNodeHealth::Ok:         dotCol = pal.statusOk; break;
                case ExplorerNodeHealth::Warning:    dotCol = pal.statusWarning; break;
                case ExplorerNodeHealth::Bottleneck: dotCol = pal.statusBottleneck; break;
                case ExplorerNodeHealth::Error:      dotCol = pal.statusError; break;
                case ExplorerNodeHealth::Muted:      dotCol = pal.statusMuted; break;
            }
            ui_icons::drawStatusDot(dl, ImVec2(dotCenterX, midY), dotRadius, ImGui::GetColorU32(dotCol));
        }

        char countBuf[48];
        if (m_cachedExplorerTree.query_active) {
            std::snprintf(countBuf, sizeof(countBuf), "(%zu/%zu)",
                          branch.matched_node_count, branch.total_node_count);
        } else {
            std::snprintf(countBuf, sizeof(countBuf), "(%zu)", branch.total_node_count);
        }
        const ImVec2 countSz = mathFont
            ? mathFont->CalcTextSizeA(fontSize * 0.92f, FLT_MAX, 0.0f, countBuf)
            : ImGui::CalcTextSize(countBuf);
        const float countX = (isRoot ? (headerMin.x + headerAvailW - 6.0f) : (dotCenterX - dotRadius - 8.0f)) - countSz.x;
        if (countX > xCursor + 20.0f) {
            dl->AddText(mathFont, fontSize * 0.92f,
                        ImVec2(countX, midY - countSz.y * 0.5f),
                        ImGui::GetColorU32(pal.textMuted), countBuf);
        }

        const float maxNameW = std::max(16.0f, countX - xCursor - 6.0f);
        const std::string dispName = truncateTextToWidth(branch.name, maxNameW);
        const ImVec4 nameCol = branch.effectively_muted ? pal.textMuted : pal.textPrimary;
        dl->AddText(ImVec2(xCursor, midY - ImGui::GetTextLineHeight() * 0.5f),
                    ImGui::GetColorU32(nameCol), dispName.c_str());
    }

    if (opened) {
        // Render child subgraphs recursively
        for (const ExplorerSubgraphNode& child : branch.child_subgraphs) {
            drawExplorerSubgraphBranch(child, selectedNodes, selectedSubgraphs, depth + 1);
        }

        // Render direct nodes
        for (const ExplorerNodeEntry& entry : branch.direct_nodes) {
            const bool isSel = selectedNodes.contains(entry.node_id);

            ImGui::PushID(static_cast<int>(entry.node_id));
            const ImVec2 rowMin = ImGui::GetCursorScreenPos();
            const float availW = ImGui::GetContentRegionAvail().x;

            const bool clicked = ImGui::Selectable("##exp_row", isSel,
                                                   ImGuiSelectableFlags_AllowDoubleClick,
                                                   ImVec2(availW, rowH));
            const bool doubleClicked = clicked && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left);
            if (clicked) {
                if (ImGui::GetIO().KeyShift && entry.subgraph_id == m_activeSubgraphId) {
                    selectNodes({entry.node_id}, /*append=*/true);
                } else {
                    focusNode(entry.node_id, /*zoomToFit=*/doubleClicked);
                }
            }

            if (ImGui::IsItemHovered()) {
                if (entry.kind != NodeKind::Recipe) {
                    ImGui::SetTooltip("%s (%s)", entry.display_name.c_str(),
                                      entry.kind == NodeKind::ResourceSource ? "Resource Import" : "Resource Export");
                } else if (!entry.machine_name.empty()) {
                    ImGui::SetTooltip("%s (%s)", entry.display_name.c_str(), entry.machine_name.c_str());
                }
            }

            ImDrawList* dl = ImGui::GetWindowDrawList();
            float xCursor = rowMin.x + 4.0f;

            // Dynamic machine icon (or resource icon for virtual terminals)
            if (entry.kind != NodeKind::Recipe) {
                if (const Resource* res = gameData.findResource(entry.virtual_resource_key)) {
                    const ImTextureID icon = IconCache::instance().getResourceIcon(m_iconPackageId, *res);
                    const float iconY = rowMin.y + (rowH - iconSize) * 0.5f;
                    dl->AddImage(icon, ImVec2(xCursor, iconY), ImVec2(xCursor + iconSize, iconY + iconSize));
                    xCursor += iconSize + 6.0f;
                }
            } else if (const Machine* mach = gameData.findMachine(entry.machine_key)) {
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
                : (entry.kind == NodeKind::ResourceSource
                       ? "Import"
                       : (entry.kind == NodeKind::ResourceSink
                              ? "Export"
                              : numfmt::formatNumber(entry.machine_count, m_graph->getDisplayPrecision())));
            const ImVec4 countCol = entry.muted
                ? pal.textMuted
                : (entry.kind == NodeKind::ResourceSource
                       ? pal.terminalSourceAccent
                       : (entry.kind == NodeKind::ResourceSink ? pal.terminalSinkAccent : pal.textPrimary));
            const ImVec2 countSz = mathFont
                ? mathFont->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, countText.c_str())
                : ImGui::CalcTextSize(countText.c_str());
            const float countX = dotCenterX - dotRadius - 8.0f - countSz.x;
            if (countX > xCursor + 24.0f) {
                dl->AddText(mathFont, fontSize,
                            ImVec2(countX, rowMin.y + (rowH - countSz.y) * 0.5f),
                            ImGui::GetColorU32(countCol),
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

        if (isRoot && branch.child_subgraphs.empty() && branch.direct_nodes.empty()) {
            ImGui::TextDisabled(
                (m_graph->getNodes().empty() && m_graph->getSubgraphs().empty())
                    ? "Graph is empty."
                    : "No nodes or subgraphs match search.");
        }

        ImGui::TreePop();
    }

    ImGui::PopID();
}

void FactoryNodeEditor::drawGraphExplorerPanel(bool focusSearch) {
    const theme::ThemePalette& pal = theme::getActiveThemePalette();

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
        "Search subgraphs, nodes, resources...",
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

    if (enterPressed) {
        if (m_cachedExplorerTree.first_match_kind == ExplorerFirstMatchKind::Subgraph) {
            focusSubgraph(m_cachedExplorerTree.first_match_id, /*zoomToFit=*/false);
        } else if (m_cachedExplorerTree.first_match_kind == ExplorerFirstMatchKind::Node) {
            focusNode(m_cachedExplorerTree.first_match_id, /*zoomToFit=*/false);
        }
    }

    ImGui::Separator();

    // Hierarchical collapsible Graph Explorer tree (§8.3)
    if (ImGui::BeginChild("##explorer_tree_scroll", ImVec2(0.0f, 0.0f), ImGuiChildFlags_None)) {
        const std::unordered_set<uint64_t> selectedNodes(
            m_selectedNodeIds.begin(), m_selectedNodeIds.end());
        const std::unordered_set<uint64_t> selectedSubgraphs(
            m_selectedSubgraphIds.begin(), m_selectedSubgraphIds.end());
        drawExplorerSubgraphBranch(m_cachedExplorerTree.root, selectedNodes, selectedSubgraphs, 0);
    }
    ImGui::EndChild();
}




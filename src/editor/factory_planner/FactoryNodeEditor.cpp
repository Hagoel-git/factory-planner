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
... [truncated for diff preview]
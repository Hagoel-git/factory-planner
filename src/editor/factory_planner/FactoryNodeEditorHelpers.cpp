#define IMGUI_DEFINE_MATH_OPERATORS
#include "FactoryNodeEditorInternal.h"
#include "imgui.h"
#include "imgui_internal.h"

#include <algorithm>
#include <cctype>
#include <cfloat>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "common/NumberFormat.h"
#include "core/graph/NodeLayout.h"
#include "editor/Theme.h"
#include "services/SettingsManager.h"

namespace factory_editor_internal {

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
    std::string_view leafName) {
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

} // namespace factory_editor_internal

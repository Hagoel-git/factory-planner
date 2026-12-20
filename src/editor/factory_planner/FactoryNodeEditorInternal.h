#ifndef FACTORY_NODE_EDITOR_INTERNAL_H
#define FACTORY_NODE_EDITOR_INTERNAL_H

#include "FactoryNodeEditor.h"
#include "imgui.h"
#include "common/NumberFormat.h"
#include "editor/Theme.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace factory_editor_internal {

constexpr float kMaxCanvasCoord = 500000000.0f;
constexpr float kMaxNodeDimension = 10000.0f;

void drawVectorChevron(ImDrawList* dl, ImVec2 center, float halfSize, bool pointRight, ImU32 col);
void drawVectorCloseCross(ImDrawList* dl, ImVec2 center, float radius, ImU32 col);
void drawVectorSortArrow(ImDrawList* dl, ImVec2 center, float halfSize, bool descending, ImU32 col);

ImU32 parseHexColorU32(std::string_view hex, ImU32 fallback);
bool parseHexColorRgb(std::string_view hex, ImVec4& out);
std::string truncateTextToWidth(const std::string& text, float maxWidth);
std::optional<double> parseOptionalFiniteDouble(std::string_view text);

std::string buildRecipePortChipTooltip(
    const GameData& gameData,
    const gamedata::RecipePort& port,
    const std::string& amountStr);
std::string buildSetupChipTooltip(const GameData& gameData, const gamedata::SetupItem& item);

bool nodeSideHasConstraintGlyph(const FactoryGraph& graph, const Node& node, bool isInput);
bool subgraphSideHasConstraintGlyph(const SubgraphCardView& card, bool isInput);

CrossingWaypointData insertCrossingWaypointData(
    const std::optional<CrossingWaypointData>& base,
    size_t index,
    const Vec2& pos,
    bool asLabelWaypoint);
std::optional<CrossingWaypointData> moveCrossingWaypointData(
    const std::optional<CrossingWaypointData>& base,
    size_t index,
    const Vec2& pos);
std::optional<CrossingWaypointData> removeCrossingWaypointData(
    const std::optional<CrossingWaypointData>& base,
    size_t index);

const char* subgraphHealthLabel(SubgraphHealth health);
ImVec4 subgraphHealthColor(const theme::ThemePalette& pal, SubgraphHealth health);
std::string formatFullSubgraphBreadcrumbPath(
    const FactoryGraph& graph,
    uint64_t subgraphId,
    std::string_view leafName = {});
ImVec2 resolveNodeSizeForBounds(const Node& node, const FactoryGraph& graph);

std::string sanitizeScalarFormat(std::string_view fmt, bool isInt, bool isS64);
std::string formatDoubleScalar(std::string_view fmt, double val);

std::optional<numfmt::SiUnitSpec> resourceSiUnitSpec(const GameData& gameData, std::string_view resourceKey);
std::string formatResourceValueWithUnit(
    const FactoryGraph& graph,
    std::string_view resourceKey,
    double canonicalRate);
std::string formatResourceDisplayRateWithUnit(
    const FactoryGraph& graph,
    std::string_view resourceKey,
    double ratePerSec);
std::string formatMetricValueString(
    const gamedata::MetricDef& mdef,
    double canonicalVal,
    const FactoryGraph& graph);
bool metricHasDisplayLocation(const gamedata::MetricDef& mdef, gamedata::MetricDisplayLocation loc);

const gamedata::Profile* findNodeProfile(const GameData& gameData, const Node& node);
std::vector<const gamedata::ParameterDef*> collectProfileParamDefs(const GameData& gameData, const Node& node);

gamedata::ParamValue defaultFallbackParamValue(const gamedata::ParameterDef& pdef);
gamedata::ParamValue resolveEffectiveParamValue(
    const Node& node,
    const gamedata::NodeEval* eval,
    const gamedata::ParameterDef& pdef);
gamedata::ParamValue resolveEffectiveGlobalValue(
    const FactoryGraph& graph,
    const gamedata::ParameterDef& gdef);
gamedata::UiWidget normalizeWidgetForType(
    gamedata::ParameterType type,
    gamedata::UiWidget requested,
    bool hasBoundedRange);

std::string getOptionDisplayLabel(const gamedata::OptionSet* os, std::string_view key);
std::string getResourceDisplayName(const GameData& gameData, std::string_view resId);

const char* evalStatusLabel(gamedata::EvalStatus st);
ImVec4 evalStatusColor(gamedata::EvalStatus st);
void drawStatusPill(const char* text, const ImVec4& accentColor);

std::string toLowerAsciiLocal(std::string_view s);

} // namespace factory_editor_internal

#endif // FACTORY_NODE_EDITOR_INTERNAL_H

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


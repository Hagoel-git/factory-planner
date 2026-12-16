#include "core/graph/NodeLayout.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace {

constexpr double kExcessDisplayEpsilon = 1e-4;

bool metricHasBodyDisplay(const gamedata::MetricDef& mdef) {
    return std::find(mdef.display.begin(), mdef.display.end(),
                     gamedata::MetricDisplayLocation::Body) != mdef.display.end();
}

const gamedata::Profile* resolveNodeProfile(const gamedata::GamePackage& pkg, const Node& node) {
    const gamedata::Machine* machine = pkg.findMachine(node.machine_key);
    if (machine) {
        if (const gamedata::Profile* p = pkg.findProfile(machine->profile)) {
            return p;
        }
    }
    return pkg.findProfile("default");
}

struct NodeViewLayoutSummary {
    size_t visible_rows = 0;
    float header_badges_est_width = 0.0f;
};

float estimateHeaderBadgesWidth(
    const gamedata::EvaluatedNodeView& view,
    const gamedata::Recipe* recipe) {
    constexpr float kCharWidthEst = 5.8f;
    constexpr float kBadgeGap = 4.0f;
    float totalW = 0.0f;
    size_t chipCount = 0;

    auto addChip = [&](float w) {
        if (w <= 0.0f) return;
        if (chipCount > 0) totalW += kBadgeGap;
        totalW += w;
        ++chipCount;
    };

    for (const auto& badge : view.header_badges) {
        if (!badge.visible) continue;
        if (badge.kind == gamedata::NodeViewBadgeKind::Setup) {
            if (recipe != nullptr) {
                for (size_t i = 0; i < recipe->setup.size(); ++i) {
                    addChip(34.0f);
                }
            }
            continue;
        }
        const float textW = static_cast<float>(badge.text.size()) * kCharWidthEst;
        const bool hasIcon =
            (badge.icon_kind != gamedata::BadgeIconRefKind::None && !badge.icon_id.empty()) ||
            (badge.kind == gamedata::NodeViewBadgeKind::Param &&
             !badge.option_set.empty() && !badge.option_key.empty());
        if (hasIcon) {
            // Reserve room for icon + label (or compact icon-only if label is empty)
            addChip(badge.text.empty() ? 16.0f : (13.0f + 2.0f + textW + 7.0f));
        } else if (!badge.text.empty()) {
            addChip(textW + 8.0f);
        }
    }
    return totalW;
}

NodeViewLayoutSummary summarizeNodeViewForLayout(
    const Node& node,
    const gamedata::GamePackage& pkg,
    const gamedata::NodeEval* eval,
    const gamedata::EvaluatedNodeView* precomputedNodeView,
    bool includeHeaderBadges) {
    NodeViewLayoutSummary out;
    if (node.is_unresolved) {
        return out;
    }

    const gamedata::Recipe* recipe = pkg.findRecipe(node.selected_recipe_key);

    if (precomputedNodeView != nullptr) {
        for (const auto& r : precomputedNodeView->rows) {
            if (r.visible) {
                ++out.visible_rows;
            }
        }
        if (includeHeaderBadges) {
            out.header_badges_est_width = estimateHeaderBadgesWidth(*precomputedNodeView, recipe);
        }
        return out;
    }

    if (eval != nullptr) {
        const gamedata::EvaluatedNodeView view = gamedata::evaluateNodeView(
            pkg, node.machine_key, node.selected_recipe_key, *eval);
        for (const auto& r : view.rows) {
            if (r.visible) {
                ++out.visible_rows;
            }
        }
        if (includeHeaderBadges) {
            out.header_badges_est_width = estimateHeaderBadgesWidth(view, recipe);
        }
        return out;
    }

    // Static fallback when neither EvaluatedNodeView nor NodeEval is provided (e.g. headless layout tests).
    const gamedata::Profile* profile = resolveNodeProfile(pkg, node);
    if (profile != nullptr && profile->node_view.has_rows) {
        for (const auto& r : profile->node_view.rows) {
            if (r.visible_if.is_present && r.visible_if.is_literal && !r.visible_if.literal_value) {
                continue;
            }
            if (r.kind == gamedata::NodeViewRowKind::Setup &&
                (recipe == nullptr || recipe->setup.empty())) {
                continue;
            }
            ++out.visible_rows;
        }
        return out;
    }

    if (profile != nullptr) {
        for (const std::string& pid : profile->params) {
            const gamedata::ParameterDef* pdef = pkg.findParameter(pid);
            if (pdef != nullptr && pdef->ui.placement == gamedata::UiPlacement::Body) {
                ++out.visible_rows;
            }
        }
    }
    for (const auto& mdef : pkg.metrics) {
        if (metricHasBodyDisplay(mdef)) {
            ++out.visible_rows;
        }
    }
    if (recipe != nullptr && !recipe->setup.empty()) {
        ++out.visible_rows;
    }
    return out;
}

} // namespace

NodeLayout computeNodeLayout(const Node& node,
                             const gamedata::GamePackage& pkg,
                             NodeDensity density,
                             const gamedata::NodeEval* eval,
                             const gamedata::EvaluatedNodeView* precomputedNodeView,
                             bool hasInputGlyph,
                             bool hasOutputGlyph) {
    using M = NodeLayoutMetrics;

    NodeLayout layout;
    layout.outsideLabelGutter = M::kOutsideLabelGutter;

    // Compact virtual ResourceSource / ResourceSink terminal card (ADD-10)
    if (node.isVirtualTerminal()) {
        layout.isTerminal = true;
        layout.isTerminalSource = (node.kind == NodeKind::ResourceSource);
        layout.showHeader = false;
        layout.showBodyExtras = false;
        layout.showResourceNames = (density != NodeDensity::Minimal);
        layout.showMachineSubtitle = false;

        const bool termHasGlyph = layout.isTerminalSource ? hasOutputGlyph : hasInputGlyph;
        const float pinColW = termHasGlyph ? M::kPinColWidthCompactGlyph : M::kPinColWidthCompact;
        const float extraGlyphW = pinColW - M::kPinColWidthCompact;
        const float width = ((density == NodeDensity::Minimal)
            ? M::kTerminalWidthCompact
            : M::kTerminalWidthDefault) + extraGlyphW;
        const float height = M::kTerminalHeight;
        layout.size = Vec2{std::ceil(width), std::ceil(height)};

        const float pinTop = (height - M::kPinRowHeight) * 0.5f;
        const float dirBoxSize = M::kLayoutEm; // 16x16 centered vertically
        const float dirTop = (height - dirBoxSize) * 0.5f;

        if (layout.isTerminalSource) {
            // [DirGlyph] [ResourceName?] [ConstraintGlyph?] [FramedIcon] [2pxAccent] [OuterSocket(right)]
            layout.terminalDirGlyphRect = Rect{6.0f, dirTop, 6.0f + dirBoxSize, dirTop + dirBoxSize};
            const float pinColStart = width - pinColW;
            layout.rightColumnRect = Rect{pinColStart, pinTop, width, pinTop + M::kPinRowHeight};
            layout.outputPinRects.emplace_back(pinColStart, pinTop, width, pinTop + M::kPinRowHeight);
            if (layout.showResourceNames) {
                layout.terminalLabelRect = Rect{
                    layout.terminalDirGlyphRect.max.x + 4.0f,
                    4.0f,
                    pinColStart - 2.0f,
                    height - 4.0f
                };
            }
        } else {
            // [OuterSocket(left)] [2pxAccent] [FramedIcon] [ConstraintGlyph?] [ResourceName?] [DirGlyph]
            const float pinColEnd = pinColW;
            layout.leftColumnRect = Rect{0.0f, pinTop, pinColEnd, pinTop + M::kPinRowHeight};
            layout.inputPinRects.emplace_back(0.0f, pinTop, pinColEnd, pinTop + M::kPinRowHeight);
            layout.terminalDirGlyphRect = Rect{
                width - 6.0f - dirBoxSize, dirTop,
                width - 6.0f, dirTop + dirBoxSize
            };
            if (layout.showResourceNames) {
                layout.terminalLabelRect = Rect{
                    pinColEnd + 2.0f,
                    4.0f,
                    layout.terminalDirGlyphRect.min.x - 4.0f,
                    height - 4.0f
                };
            }
        }
        return layout;
    }

    layout.showHeader = (density != NodeDensity::Minimal);
    layout.showBodyExtras = (density != NodeDensity::Minimal);
    layout.showResourceNames = (density == NodeDensity::Detailed);
    layout.showMachineSubtitle = (density == NodeDensity::Detailed);

    size_t visibleInputs = 0;
    size_t visibleOutputs = 0;
    if (eval != nullptr) {
        const bool evalActive = (eval->status == gamedata::EvalStatus::OK ||
                                 eval->status == gamedata::EvalStatus::WARNING);
        if (evalActive) {
            for (const auto& ep : eval->ports) {
                if (!ep.active || ep.amount_per_craft <= 1e-9 || ep.resource.empty()) {
                    continue;
                }
                if (pkg.findResource(ep.resource) == nullptr) {
                    continue;
                }
                if (ep.dir == "in") {
                    ++visibleInputs;
                } else if (ep.dir == "out") {
                    ++visibleOutputs;
                }
            }
        }
    } else if (!node.is_unresolved) {
        visibleInputs = node.input_ports.size();
        visibleOutputs = node.output_ports.size();
    }

    const NodeViewLayoutSummary nvSummary = (layout.showBodyExtras || layout.showHeader)
        ? summarizeNodeViewForLayout(node, pkg, eval, precomputedNodeView, layout.showHeader)
        : NodeViewLayoutSummary{};
    const size_t bodyRowCount = layout.showBodyExtras ? nvSummary.visible_rows : 0u;

    const float leftPinW = layout.showResourceNames
        ? (M::kPinColWidthDetailed + (hasInputGlyph ? (M::kPinColWidthCompactGlyph - M::kPinColWidthCompact) : 0.0f))
        : (hasInputGlyph ? M::kPinColWidthCompactGlyph : M::kPinColWidthCompact);
    const float rightPinW = layout.showResourceNames
        ? (M::kPinColWidthDetailed + (hasOutputGlyph ? (M::kPinColWidthCompactGlyph - M::kPinColWidthCompact) : 0.0f))
        : (hasOutputGlyph ? M::kPinColWidthCompactGlyph : M::kPinColWidthCompact);
    const float leftWidth = (visibleInputs > 0) ? leftPinW : 0.0f;
    const float rightWidth = (visibleOutputs > 0) ? rightPinW : 0.0f;

    float middleWidth = layout.showMachineSubtitle ? 76.0f : M::kMiddleMinWidth;

    auto columnHeightForRows = [](size_t count, float rowH, float spacing) -> float {
        if (count == 0) return 0.0f;
        return static_cast<float>(count) * rowH + static_cast<float>(count - 1) * spacing;
    };

    const float inputsHeight = columnHeightForRows(visibleInputs, M::kPinRowHeight, M::kPinRowSpacing);
    const float outputsHeight = columnHeightForRows(visibleOutputs, M::kPinRowHeight, M::kPinRowSpacing);

    float middleHeight = M::kMachineIconSize + M::kBodyRowSpacing + M::kMachineCountHeight;
    if (layout.showMachineSubtitle) {
        middleHeight += 2.0f + M::kMachineSubtitleHeight;
    }

    const float bodyHeight = std::max({inputsHeight, middleHeight, outputsHeight, M::kMachineIconSize});

    // Edge-flush pin columns (0 px horizontal outer padding when pins exist so outer sockets sit on the node border;
    // kPaddingX on sides with no pin column).
    const float leftSidePad = (leftWidth > 0.0f) ? 0.0f : M::kPaddingX;
    const float rightSidePad = (rightWidth > 0.0f) ? 0.0f : M::kPaddingX;

    float contentWidth = leftSidePad + middleWidth + rightSidePad;
    if (leftWidth > 0.0f) {
        contentWidth += leftWidth + M::kColumnGap;
    }
    if (rightWidth > 0.0f) {
        contentWidth += rightWidth + M::kColumnGap;
    }

    float totalWidth = std::ceil(contentWidth);
    float minCardWidth = layout.showHeader ? M::kMinHeaderWidth : 0.0f;
    if (bodyRowCount > 0) {
        minCardWidth = std::max(minCardWidth, M::kMinFooterWidth);
    }
    if (layout.showHeader && nvSummary.header_badges_est_width > 0.0f) {
        // Reserve room for title + active header badges on compact Default-density cards,
        // capped below Detailed density so badge-heavy nodes stay compact.
        constexpr float kHeaderMarginsAndTitle = 12.0f + 58.0f + 4.0f;
        constexpr float kMaxHeaderBadgeExpandWidth = 176.0f;
        const float badgeMinW = std::min(
            kMaxHeaderBadgeExpandWidth,
            std::ceil(kHeaderMarginsAndTitle + nvSummary.header_badges_est_width));
        minCardWidth = std::max(minCardWidth, badgeMinW);
    }
    if (totalWidth < minCardWidth) {
        const float extra = minCardWidth - totalWidth;
        middleWidth += extra;
        totalWidth = minCardWidth;
    }

    const float footerRowsHeight = columnHeightForRows(bodyRowCount, M::kBodyRowHeight, M::kBodyRowSpacing);
    const float footerHeight = (bodyRowCount > 0)
        ? (M::kFooterPaddingY + footerRowsHeight + M::kFooterPaddingY)
        : 0.0f;

    const float topPad = layout.showHeader ? 0.0f : M::kPaddingY;
    const float headerBand = layout.showHeader ? (M::kHeaderHeight + M::kHeaderGap) : 0.0f;
    const float totalHeight = std::ceil(topPad + headerBand + bodyHeight + M::kPaddingY + footerHeight);

    layout.size = Vec2{totalWidth, totalHeight};

    float cursorY = topPad;
    if (layout.showHeader) {
        layout.headerRect = Rect{0.0f, 0.0f, totalWidth, M::kHeaderHeight};
        cursorY = headerBand;
    }

    const float bodyTop = cursorY;
    const float bodyBottom = bodyTop + bodyHeight;
    float cursorX = leftSidePad;

    if (leftWidth > 0.0f) {
        layout.leftColumnRect = Rect{cursorX, bodyTop, cursorX + leftWidth, bodyBottom};
        float pinY = bodyTop + (bodyHeight - inputsHeight) * 0.5f;
        layout.inputPinRects.reserve(visibleInputs);
        for (size_t i = 0; i < visibleInputs; ++i) {
            layout.inputPinRects.emplace_back(cursorX, pinY, cursorX + leftWidth, pinY + M::kPinRowHeight);
            pinY += M::kPinRowHeight + M::kPinRowSpacing;
        }
        cursorX += leftWidth + M::kColumnGap;
    }

    layout.middleColumnRect = Rect{cursorX, bodyTop, cursorX + middleWidth, bodyBottom};
    {
        float midY = bodyTop + (bodyHeight - middleHeight) * 0.5f;
        const float iconX = cursorX + (middleWidth - M::kMachineIconSize) * 0.5f;
        layout.machineIconRect = Rect{iconX, midY, iconX + M::kMachineIconSize, midY + M::kMachineIconSize};
        midY += M::kMachineIconSize + M::kBodyRowSpacing;

        layout.machineCountRect = Rect{cursorX, midY, cursorX + middleWidth, midY + M::kMachineCountHeight};
        midY += M::kMachineCountHeight;

        if (layout.showMachineSubtitle) {
            midY += 2.0f;
            layout.machineSubtitleRect = Rect{cursorX, midY, cursorX + middleWidth, midY + M::kMachineSubtitleHeight};
            midY += M::kMachineSubtitleHeight;
        }
    }
    cursorX += middleWidth;

    if (rightWidth > 0.0f) {
        cursorX += M::kColumnGap;
        layout.rightColumnRect = Rect{cursorX, bodyTop, cursorX + rightWidth, bodyBottom};
        float pinY = bodyTop + (bodyHeight - outputsHeight) * 0.5f;
        layout.outputPinRects.reserve(visibleOutputs);
        for (size_t i = 0; i < visibleOutputs; ++i) {
            layout.outputPinRects.emplace_back(cursorX, pinY, cursorX + rightWidth, pinY + M::kPinRowHeight);
            pinY += M::kPinRowHeight + M::kPinRowSpacing;
        }
    }

    // Full-width bottom footer band for node_view.rows (keeps pin/machine columns compact & void-free)
    if (bodyRowCount > 0) {
        const float footerTop = bodyBottom + M::kPaddingY;
        layout.footerRect = Rect{0.0f, footerTop, layout.size.x, layout.size.y};
        float rowY = footerTop + M::kFooterPaddingY;
        const float rowLeft = M::kPaddingX + 1.0f;
        const float rowRight = layout.size.x - M::kPaddingX - 1.0f;
        layout.bodyRowRects.reserve(bodyRowCount);
        for (size_t i = 0; i < bodyRowCount; ++i) {
            layout.bodyRowRects.emplace_back(rowLeft, rowY, rowRight, rowY + M::kBodyRowHeight);
            rowY += M::kBodyRowHeight + M::kBodyRowSpacing;
        }
    }

    return layout;
}

NodeLayout computeSubgraphCardLayout(const SubgraphCardView& card,
                                     NodeDensity density) {
    using M = NodeLayoutMetrics;

    NodeLayout layout;
    layout.isSubgraphCard = true;
    layout.outsideLabelGutter = M::kOutsideLabelGutter;
    // Subgraph Cards always show their header (name is the container's identity, §4.2).
    layout.showHeader = true;
    layout.showResourceNames = (density == NodeDensity::Detailed);
    layout.showMachineSubtitle = false;
    layout.showBodyExtras = (density == NodeDensity::Detailed);

    bool hasInputGlyph = false;
    for (const auto& p : card.input_pins) {
        if (p.has_constraint || p.has_formula_error) {
            hasInputGlyph = true;
            break;
        }
    }
    bool hasOutputGlyph = false;
    for (const auto& p : card.output_pins) {
        if (p.has_constraint || p.has_formula_error) {
            hasOutputGlyph = true;
            break;
        }
    }

    const size_t visibleInputs = card.input_pins.size();
    const size_t visibleOutputs = card.output_pins.size();

    const float leftPinW = layout.showResourceNames
        ? (M::kPinColWidthDetailed + (hasInputGlyph ? (M::kPinColWidthCompactGlyph - M::kPinColWidthCompact) : 0.0f))
        : (hasInputGlyph ? M::kPinColWidthCompactGlyph : M::kPinColWidthCompact);
    const float rightPinW = layout.showResourceNames
        ? (M::kPinColWidthDetailed + (hasOutputGlyph ? (M::kPinColWidthCompactGlyph - M::kPinColWidthCompact) : 0.0f))
        : (hasOutputGlyph ? M::kPinColWidthCompactGlyph : M::kPinColWidthCompact);
    const float leftWidth = (visibleInputs > 0) ? leftPinW : 0.0f;
    const float rightWidth = (visibleOutputs > 0) ? rightPinW : 0.0f;

    float middleWidth = 68.0f;
    if (density == NodeDensity::Default) {
        middleWidth = 84.0f;
    } else if (density == NodeDensity::Detailed) {
        middleWidth = 88.0f;
    }

    auto columnHeightForRows = [](size_t count, float rowH, float spacing) -> float {
        if (count == 0) return 0.0f;
        return static_cast<float>(count) * rowH + static_cast<float>(count - 1) * spacing;
    };

    const float inputsHeight = columnHeightForRows(visibleInputs, M::kPinRowHeight, M::kPinRowSpacing);
    const float outputsHeight = columnHeightForRows(visibleOutputs, M::kPinRowHeight, M::kPinRowSpacing);

    const float iconSize = (density == NodeDensity::Minimal)
        ? M::kSubgraphMinimalIconSize
        : M::kMachineIconSize;

    const size_t middleMetricCount = (density == NodeDensity::Default)
        ? std::min(card.summary_metrics.size(), M::kSubgraphDefaultMaxMetrics)
        : 0u;
    const size_t footerRowCount = (density == NodeDensity::Detailed)
        ? card.summary_metrics.size()
        : 0u;

    float middleHeight = iconSize + M::kBodyRowSpacing + M::kMachineCountHeight;
    if (layout.showMachineSubtitle) {
        middleHeight += 2.0f + M::kMachineSubtitleHeight;
    }
    if (middleMetricCount > 0) {
        middleHeight += 2.0f + columnHeightForRows(middleMetricCount, M::kSubgraphMetricLineHeight, 2.0f);
    }

    const float bodyHeight = std::max({inputsHeight, middleHeight, outputsHeight, iconSize});

    const float leftSidePad = (leftWidth > 0.0f) ? 0.0f : M::kPaddingX;
    const float rightSidePad = (rightWidth > 0.0f) ? 0.0f : M::kPaddingX;

    float contentWidth = leftSidePad + middleWidth + rightSidePad;
    if (leftWidth > 0.0f) {
        contentWidth += leftWidth + M::kColumnGap;
    }
    if (rightWidth > 0.0f) {
        contentWidth += rightWidth + M::kColumnGap;
    }

    float totalWidth = std::ceil(contentWidth);
    float minCardWidth = M::kMinHeaderWidth;
    if (footerRowCount > 0) {
        minCardWidth = std::max(minCardWidth, M::kMinFooterWidth);
    }
    if (totalWidth < minCardWidth) {
        const float extra = minCardWidth - totalWidth;
        middleWidth += extra;
        totalWidth = minCardWidth;
    }

    const float footerRowsHeight = columnHeightForRows(footerRowCount, M::kBodyRowHeight, M::kBodyRowSpacing);
    const float footerHeight = (footerRowCount > 0)
        ? (M::kFooterPaddingY + footerRowsHeight + M::kFooterPaddingY)
        : 0.0f;

    const float headerBand = M::kHeaderHeight + M::kHeaderGap;
    const float totalHeight = std::ceil(headerBand + bodyHeight + M::kPaddingY + footerHeight);

    layout.size = Vec2{totalWidth, totalHeight};
    layout.headerRect = Rect{0.0f, 0.0f, totalWidth, M::kHeaderHeight};

    const float bodyTop = headerBand;
    const float bodyBottom = bodyTop + bodyHeight;
    float cursorX = leftSidePad;

    if (leftWidth > 0.0f) {
        layout.leftColumnRect = Rect{cursorX, bodyTop, cursorX + leftWidth, bodyBottom};
        float pinY = bodyTop + (bodyHeight - inputsHeight) * 0.5f;
        layout.inputPinRects.reserve(visibleInputs);
        for (size_t i = 0; i < visibleInputs; ++i) {
            layout.inputPinRects.emplace_back(cursorX, pinY, cursorX + leftWidth, pinY + M::kPinRowHeight);
            pinY += M::kPinRowHeight + M::kPinRowSpacing;
        }
        cursorX += leftWidth + M::kColumnGap;
    }

    layout.middleColumnRect = Rect{cursorX, bodyTop, cursorX + middleWidth, bodyBottom};
    {
        float midY = bodyTop + (bodyHeight - middleHeight) * 0.5f;
        const float iconX = cursorX + (middleWidth - iconSize) * 0.5f;
        layout.machineIconRect = Rect{iconX, midY, iconX + iconSize, midY + iconSize};
        midY += iconSize + M::kBodyRowSpacing;

        layout.machineCountRect = Rect{cursorX, midY, cursorX + middleWidth, midY + M::kMachineCountHeight};
        midY += M::kMachineCountHeight;

        if (layout.showMachineSubtitle) {
            midY += 2.0f;
            layout.machineSubtitleRect = Rect{cursorX, midY, cursorX + middleWidth, midY + M::kMachineSubtitleHeight};
            midY += M::kMachineSubtitleHeight;
        }

        if (middleMetricCount > 0) {
            midY += 2.0f;
            layout.middleMetricRects.reserve(middleMetricCount);
            for (size_t i = 0; i < middleMetricCount; ++i) {
                layout.middleMetricRects.emplace_back(
                    cursorX, midY, cursorX + middleWidth, midY + M::kSubgraphMetricLineHeight);
                midY += M::kSubgraphMetricLineHeight + 2.0f;
            }
        }
    }
    cursorX += middleWidth;

    if (rightWidth > 0.0f) {
        cursorX += M::kColumnGap;
        layout.rightColumnRect = Rect{cursorX, bodyTop, cursorX + rightWidth, bodyBottom};
        float pinY = bodyTop + (bodyHeight - outputsHeight) * 0.5f;
        layout.outputPinRects.reserve(visibleOutputs);
        for (size_t i = 0; i < visibleOutputs; ++i) {
            layout.outputPinRects.emplace_back(cursorX, pinY, cursorX + rightWidth, pinY + M::kPinRowHeight);
            pinY += M::kPinRowHeight + M::kPinRowSpacing;
        }
    }

    if (footerRowCount > 0) {
        const float footerTop = bodyBottom + M::kPaddingY;
        layout.footerRect = Rect{0.0f, footerTop, layout.size.x, layout.size.y};
        float rowY = footerTop + M::kFooterPaddingY;
        const float rowLeft = M::kPaddingX + 1.0f;
        const float rowRight = layout.size.x - M::kPaddingX - 1.0f;
        layout.bodyRowRects.reserve(footerRowCount);
        for (size_t i = 0; i < footerRowCount; ++i) {
            layout.bodyRowRects.emplace_back(rowLeft, rowY, rowRight, rowY + M::kBodyRowHeight);
            rowY += M::kBodyRowHeight + M::kBodyRowSpacing;
        }
    }

    return layout;
}

NodeLayout computePortalCardLayout(const BoundaryPortalView& portal,
                                   NodeDensity density) {
    using M = NodeLayoutMetrics;

    NodeLayout layout;
    layout.isTerminal = true;
    layout.isPortal = true;
    layout.isTerminalSource = portal.is_incoming;
    layout.outsideLabelGutter = M::kOutsideLabelGutter;
    layout.showHeader = false;
    layout.showBodyExtras = false;
    layout.showResourceNames = (density != NodeDensity::Minimal);
    layout.showMachineSubtitle = false;

    const float pinColW = M::kPinColWidthCompact;
    const float width = (density == NodeDensity::Minimal)
        ? M::kTerminalWidthCompact
        : M::kTerminalWidthDefault;
    const float height = M::kTerminalHeight;
    layout.size = Vec2{std::ceil(width), std::ceil(height)};

    const float pinTop = (height - M::kPinRowHeight) * 0.5f;
    const float dirBoxSize = M::kLayoutEm;
    const float dirTop = (height - dirBoxSize) * 0.5f;

    if (portal.is_incoming) {
        // Incoming left portal (outputs into active subgraph): right outer socket
        layout.terminalDirGlyphRect = Rect{6.0f, dirTop, 6.0f + dirBoxSize, dirTop + dirBoxSize};
        const float pinColStart = width - pinColW;
        layout.rightColumnRect = Rect{pinColStart, pinTop, width, pinTop + M::kPinRowHeight};
        layout.outputPinRects.emplace_back(pinColStart, pinTop, width, pinTop + M::kPinRowHeight);
        if (layout.showResourceNames) {
            layout.terminalLabelRect = Rect{
                layout.terminalDirGlyphRect.max.x + 4.0f,
                4.0f,
                pinColStart - 2.0f,
                height - 4.0f
            };
        }
    } else {
        // Outgoing right portal (receives from active subgraph): left outer socket
        const float pinColEnd = pinColW;
        layout.leftColumnRect = Rect{0.0f, pinTop, pinColEnd, pinTop + M::kPinRowHeight};
        layout.inputPinRects.emplace_back(0.0f, pinTop, pinColEnd, pinTop + M::kPinRowHeight);
        layout.terminalDirGlyphRect = Rect{
            width - 6.0f - dirBoxSize, dirTop,
            width - 6.0f, dirTop + dirBoxSize
        };
        if (layout.showResourceNames) {
            layout.terminalLabelRect = Rect{
                pinColEnd + 2.0f,
                4.0f,
                layout.terminalDirGlyphRect.min.x - 4.0f,
                height - 4.0f
            };
        }
    }

    return layout;
}

PinRowGeometry computePinRowGeometry(const Rect& rowRect,
                                     bool isInput,
                                     float cardWidth,
                                     bool showLabel,
                                     bool hasGlyphSpace) {
    using M = NodeLayoutMetrics;

    PinRowGeometry g;
    g.rowRect = rowRect;

    const float midY = (rowRect.min.y + rowRect.max.y) * 0.5f;
    const float accentHalfH = M::kPinAccentHeight * 0.5f;
    const float frameHalf = M::kPinIconOuterSize * 0.5f;
    const float innerHalf = M::kPinIconInnerSize * 0.5f;

    if (isInput) {
        // Left edge socket -> 2px accent -> framed icon -> optional constraint glyph -> optional detailed name
        g.socketCenter = Vec2{0.0f, midY};
        const float accentLeft = 4.5f;
        const float accentRight = accentLeft + M::kPinAccentWidth; // 6.5
        g.accentRect = Rect{accentLeft, midY - accentHalfH, accentRight, midY + accentHalfH};

        const float frameLeft = 8.0f;
        const float frameRight = frameLeft + M::kPinIconOuterSize; // 28.0
        g.iconFrameRect = Rect{frameLeft, midY - frameHalf, frameRight, midY + frameHalf};
        g.iconInnerRect = Rect{frameLeft + M::kPinIconFramePad, midY - innerHalf,
                               frameRight - M::kPinIconFramePad, midY + innerHalf};

        g.glyphCenter = Vec2{frameRight + 2.0f + M::kPinGlyphSize * 0.5f, midY}; // 35.75

        const float labelLeft = hasGlyphSpace
            ? (M::kPinColWidthCompactGlyph + 1.0f)
            : (M::kPinColWidthCompact + 2.0f);
        if (showLabel && rowRect.max.x > labelLeft + 8.0f) {
            g.labelRect = Rect{labelLeft, rowRect.min.y + 1.0f, rowRect.max.x - 4.0f, rowRect.max.y - 1.0f};
        }

        // Tight hit box covering outer socket through icon frame (never intruding into body or labels)
        g.hitRect = Rect{
            -M::kPinSocketRadius - 2.0f,
            rowRect.min.y,
            frameRight + 2.0f,
            rowRect.max.y
        };
    } else {
        // Exact mirror on right edge
        g.socketCenter = Vec2{cardWidth, midY};
        const float accentRight = cardWidth - 4.5f;
        const float accentLeft = accentRight - M::kPinAccentWidth;
        g.accentRect = Rect{accentLeft, midY - accentHalfH, accentRight, midY + accentHalfH};

        const float frameRight = cardWidth - 8.0f;
        const float frameLeft = frameRight - M::kPinIconOuterSize;
        g.iconFrameRect = Rect{frameLeft, midY - frameHalf, frameRight, midY + frameHalf};
        g.iconInnerRect = Rect{frameLeft + M::kPinIconFramePad, midY - innerHalf,
                               frameRight - M::kPinIconFramePad, midY + innerHalf};

        g.glyphCenter = Vec2{frameLeft - 2.0f - M::kPinGlyphSize * 0.5f, midY};

        const float labelRight = cardWidth - (hasGlyphSpace
            ? (M::kPinColWidthCompactGlyph + 1.0f)
            : (M::kPinColWidthCompact + 2.0f));
        if (showLabel && labelRight > rowRect.min.x + 8.0f) {
            g.labelRect = Rect{rowRect.min.x + 4.0f, rowRect.min.y + 1.0f, labelRight, rowRect.max.y - 1.0f};
        }

        g.hitRect = Rect{
            frameLeft - 2.0f,
            rowRect.min.y,
            cardWidth + M::kPinSocketRadius + 2.0f,
            rowRect.max.y
        };
    }

    return g;
}

PinVisualState resolvePinVisualState(
    bool isInput,
    bool isConnected,
    double userConstraint,
    ConstraintMode userMode,
    ConstraintMode resolvedMode,
    double excessRate,
    double goalSaturation,
    bool isBottlenecked,
    bool isBindingCap,
    bool hasFormulaError) {
    PinVisualState st;
    st.is_unconnected = !isConnected;
    st.has_excess = (!isInput && isConnected && excessRate > kExcessDisplayEpsilon);
    st.is_bottlenecked = isBottlenecked;
    st.is_active_cap = isBindingCap;
    st.has_formula_error = hasFormulaError;
    st.saturation = goalSaturation;

    // 1. Distinct colorblind-safe socket shape
    if (st.has_excess) {
        st.socket_shape = PinSocketShape::DoubleRingCircle;
    } else if (st.is_unconnected && isInput) {
        st.socket_shape = PinSocketShape::HollowDiamond;
    } else if (st.is_unconnected && !isInput) {
        st.socket_shape = PinSocketShape::HollowCircle;
    } else {
        st.socket_shape = PinSocketShape::FilledCircle;
    }

    // 2. Opaque-safe 2px edge accent & icon frame status color
    if (hasFormulaError) {
        st.accent = PinStatusAccent::InvalidFormula;
    } else if (isBottlenecked) {
        st.accent = PinStatusAccent::Bottlenecked;
    } else if (st.has_excess) {
        st.accent = PinStatusAccent::Excess;
    } else if (st.is_unconnected && isInput) {
        st.accent = PinStatusAccent::UnconnectedInput;
    } else if (st.is_unconnected && !isInput) {
        st.accent = PinStatusAccent::UnconnectedOutput;
    } else {
        st.accent = PinStatusAccent::None;
    }

    // 3. Vector constraint glyph (replaces [T]/[L]/[P]/[!*])
    if (hasFormulaError) {
        st.constraint_glyph = ConstraintGlyphKind::Error;
    } else if (userConstraint >= 0.0) {
        const ConstraintMode effective = (resolvedMode != ConstraintMode::AUTO) ? resolvedMode : userMode;
        switch (effective) {
            case ConstraintMode::LIMIT:  st.constraint_glyph = ConstraintGlyphKind::Limit; break;
            case ConstraintMode::PUSH:   st.constraint_glyph = ConstraintGlyphKind::Push; break;
            case ConstraintMode::TARGET:
            case ConstraintMode::AUTO:
            default:                     st.constraint_glyph = ConstraintGlyphKind::Target; break;
        }
    } else if (userMode == ConstraintMode::PUSH) {
        st.constraint_glyph = ConstraintGlyphKind::Push;
    } else {
        st.constraint_glyph = ConstraintGlyphKind::None;
    }

    // 4. Floating outside label rule (D-UI-4, REV-5):
    // Unconnected pins always show their rate pill outside the socket;
    // wired outputs with excess show floating amber +excess;
    // bottlenecked wired pins show compact actual/target + saturation bar;
    // normal satisfied wired pins stay ultra-clean (flow shown on wire pills from 6.8).
    st.show_outside_label = st.is_unconnected || st.has_excess || st.is_bottlenecked;

    return st;
}

PinVisualState resolveProxyPinVisualState(const ProxyPinView& pin) {
    PinVisualState st;
    const bool isInput = !pin.is_output;
    const bool hasOpenOrStub = pin.has_unwired_ports || pin.has_stub_terminals;
    const bool wiredOnly = pin.has_crossing_wires && !hasOpenOrStub;
    const bool openOrStubOnly = !pin.has_crossing_wires && hasOpenOrStub;
    const bool stubOnly = !pin.has_crossing_wires && !pin.has_unwired_ports && pin.has_stub_terminals;
    const bool mixed = pin.has_crossing_wires && hasOpenOrStub;

    st.is_unconnected = openOrStubOnly;
    st.has_excess = (pin.is_output && pin.has_crossing_wires && pin.excess_rate > kExcessDisplayEpsilon);
    st.is_bottlenecked = pin.is_bottlenecked;
    st.is_active_cap = pin.is_active_cap;
    st.has_formula_error = pin.has_formula_error;
    st.saturation = pin.min_goal_saturation;

    // 1. Socket shape (Subgraphs spec §4.2)
    if (st.has_excess) {
        st.socket_shape = PinSocketShape::DoubleRingCircle;
    } else if (openOrStubOnly && isInput) {
        st.socket_shape = PinSocketShape::HollowDiamond;
    } else if (openOrStubOnly && !isInput) {
        st.socket_shape = PinSocketShape::HollowCircle;
    } else {
        // Both wiredOnly and mixed use FilledCircle
        st.socket_shape = PinSocketShape::FilledCircle;
    }

    // 2. 2px edge accent
    if (pin.has_formula_error) {
        st.accent = PinStatusAccent::InvalidFormula;
    } else if (pin.is_bottlenecked) {
        st.accent = PinStatusAccent::Bottlenecked;
    } else if (st.has_excess) {
        st.accent = PinStatusAccent::Excess;
    } else if (stubOnly || (mixed && !pin.has_unwired_ports && pin.has_stub_terminals)) {
        st.accent = isInput ? PinStatusAccent::TerminalSource : PinStatusAccent::TerminalSink;
    } else if (openOrStubOnly || mixed) {
        st.accent = isInput ? PinStatusAccent::UnconnectedInput : PinStatusAccent::UnconnectedOutput;
    } else if (wiredOnly) {
        st.accent = PinStatusAccent::None;
    }

    // 3. Constraint glyph
    if (pin.has_formula_error) {
        st.constraint_glyph = ConstraintGlyphKind::Error;
    } else if (pin.has_constraint) {
        const ConstraintMode effective = (pin.single_resolved_mode != ConstraintMode::AUTO)
            ? pin.single_resolved_mode
            : pin.single_user_mode;
        switch (effective) {
            case ConstraintMode::LIMIT:  st.constraint_glyph = ConstraintGlyphKind::Limit; break;
            case ConstraintMode::PUSH:   st.constraint_glyph = ConstraintGlyphKind::Push; break;
            case ConstraintMode::TARGET:
            case ConstraintMode::AUTO:
            default:                     st.constraint_glyph = ConstraintGlyphKind::Target; break;
        }
    } else {
        st.constraint_glyph = ConstraintGlyphKind::None;
    }

    // 4. Outside floating rate pill: unwired/stub-only, mixed (+unwired/stub rate), excess (+excess_rate), or bottlenecked
    st.show_outside_label = openOrStubOnly || mixed || st.has_excess || st.is_bottlenecked;
    return st;
}

PinDragHighlight evaluatePinDragHighlight(
    uint64_t dragPinId,
    uint64_t dragNodeId,
    bool dragIsInput,
    std::string_view dragResourceKey,
    uint64_t candidatePinId,
    uint64_t candidateNodeId,
    bool candidateIsInput,
    std::string_view candidateResourceKey,
    bool candidateActive) {
    if (dragPinId == static_cast<uint64_t>(-1)) {
        return PinDragHighlight::Neutral;
    }
    if (candidatePinId == dragPinId) {
        return PinDragHighlight::SourcePin;
    }
    if (!candidateActive || dragResourceKey.empty() || candidateResourceKey.empty()) {
        return PinDragHighlight::Incompatible;
    }
    if (candidateNodeId != dragNodeId &&
        candidateIsInput != dragIsInput &&
        candidateResourceKey == dragResourceKey) {
        return PinDragHighlight::Compatible;
    }
    return PinDragHighlight::Incompatible;
}

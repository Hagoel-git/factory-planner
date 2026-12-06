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

size_t countVisibleNodeViewRows(
    const Node& node,
    const gamedata::GamePackage& pkg,
    const gamedata::NodeEval* eval,
    const gamedata::EvaluatedNodeView* precomputedNodeView) {
    if (node.is_unresolved) {
        return 0;
    }

    if (precomputedNodeView != nullptr) {
        size_t count = 0;
        for (const auto& r : precomputedNodeView->rows) {
            if (r.visible) {
                ++count;
            }
        }
        return count;
    }

    if (eval != nullptr) {
        const gamedata::EvaluatedNodeView view = gamedata::evaluateNodeView(
            pkg, node.machine_key, node.selected_recipe_key, *eval);
        size_t count = 0;
        for (const auto& r : view.rows) {
            if (r.visible) {
                ++count;
            }
        }
        return count;
    }

    // Static fallback when neither EvaluatedNodeView nor NodeEval is provided (e.g. headless layout tests).
    const gamedata::Recipe* recipe = pkg.findRecipe(node.selected_recipe_key);
    const gamedata::Profile* profile = resolveNodeProfile(pkg, node);
    if (profile != nullptr && profile->node_view.is_present) {
        size_t count = 0;
        for (const auto& r : profile->node_view.rows) {
            if (r.visible_if.is_present && r.visible_if.is_literal && !r.visible_if.literal_value) {
                continue;
            }
            if (r.kind == gamedata::NodeViewRowKind::Setup &&
                (recipe == nullptr || recipe->setup.empty())) {
                continue;
            }
            ++count;
        }
        return count;
    }

    size_t count = 0;
    if (profile != nullptr) {
        for (const std::string& pid : profile->params) {
            const gamedata::ParameterDef* pdef = pkg.findParameter(pid);
            if (pdef != nullptr && pdef->ui.placement == gamedata::UiPlacement::Body) {
                ++count;
            }
        }
    }
    for (const auto& mdef : pkg.metrics) {
        if (metricHasBodyDisplay(mdef)) {
            ++count;
        }
    }
    if (recipe != nullptr && !recipe->setup.empty()) {
        ++count;
    }
    return count;
}

} // namespace

NodeLayout computeNodeLayout(const Node& node,
                             const gamedata::GamePackage& pkg,
                             NodeDensity density,
                             const gamedata::NodeEval* eval,
                             const gamedata::EvaluatedNodeView* precomputedNodeView) {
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

        const float width = (density == NodeDensity::Minimal)
            ? M::kTerminalWidthCompact
            : M::kTerminalWidthDefault;
        const float height = M::kTerminalHeight;
        layout.size = Vec2{std::ceil(width), std::ceil(height)};

        const float pinTop = (height - M::kPinRowHeight) * 0.5f;
        const float dirBoxSize = M::kLayoutEm; // 16x16 centered vertically
        const float dirTop = (height - dirBoxSize) * 0.5f;

        if (layout.isTerminalSource) {
            // [DirGlyph] [ResourceName?] [ConstraintGlyph] [FramedIcon] [2pxAccent] [OuterSocket(right)]
            layout.terminalDirGlyphRect = Rect{6.0f, dirTop, 6.0f + dirBoxSize, dirTop + dirBoxSize};
            const float pinColStart = width - M::kPinColWidthCompact;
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
            // [OuterSocket(left)] [2pxAccent] [FramedIcon] [ConstraintGlyph] [ResourceName?] [DirGlyph]
            const float pinColEnd = M::kPinColWidthCompact;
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

    const size_t bodyRowCount = layout.showBodyExtras
        ? countVisibleNodeViewRows(node, pkg, eval, precomputedNodeView)
        : 0u;

    const float pinColWidth = layout.showResourceNames ? M::kPinColWidthDetailed : M::kPinColWidthCompact;
    const float leftWidth = (visibleInputs > 0) ? pinColWidth : 0.0f;
    const float rightWidth = (visibleOutputs > 0) ? pinColWidth : 0.0f;
    float middleWidth = (bodyRowCount > 0 || layout.showMachineSubtitle)
        ? M::kMiddleBodyWidth
        : M::kMiddleMinWidth;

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
    if (bodyRowCount > 0) {
        middleHeight += M::kBodyRowSpacing + columnHeightForRows(bodyRowCount, M::kBodyRowHeight, M::kBodyRowSpacing);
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
    if (layout.showHeader && totalWidth < M::kMinHeaderWidth) {
        const float extra = M::kMinHeaderWidth - totalWidth;
        middleWidth += extra;
        totalWidth = M::kMinHeaderWidth;
    }

    const float topPad = layout.showHeader ? 0.0f : M::kPaddingY;
    const float headerBand = layout.showHeader ? (M::kHeaderHeight + M::kHeaderGap) : 0.0f;
    const float totalHeight = std::ceil(topPad + headerBand + bodyHeight + M::kPaddingY);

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

        if (bodyRowCount > 0) {
            midY += M::kBodyRowSpacing;
            layout.bodyRowRects.reserve(bodyRowCount);
            for (size_t i = 0; i < bodyRowCount; ++i) {
                layout.bodyRowRects.emplace_back(cursorX, midY, cursorX + middleWidth, midY + M::kBodyRowHeight);
                midY += M::kBodyRowHeight + M::kBodyRowSpacing;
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

    return layout;
}

PinRowGeometry computePinRowGeometry(const Rect& rowRect,
                                     bool isInput,
                                     float cardWidth,
                                     bool showLabel) {
    using M = NodeLayoutMetrics;

    PinRowGeometry g;
    g.rowRect = rowRect;

    const float midY = (rowRect.min.y + rowRect.max.y) * 0.5f;
    const float accentHalfH = M::kPinAccentHeight * 0.5f;
    const float frameHalf = M::kPinIconOuterSize * 0.5f;
    const float innerHalf = M::kPinIconInnerSize * 0.5f;

    if (isInput) {
        // Left edge socket -> 2px accent -> framed icon -> constraint glyph -> optional detailed name
        g.socketCenter = Vec2{0.0f, midY};
        const float accentLeft = 5.5f;
        const float accentRight = accentLeft + M::kPinAccentWidth; // 7.5
        g.accentRect = Rect{accentLeft, midY - accentHalfH, accentRight, midY + accentHalfH};

        const float frameLeft = 9.5f;
        const float frameRight = frameLeft + M::kPinIconOuterSize; // 30.5
        g.iconFrameRect = Rect{frameLeft, midY - frameHalf, frameRight, midY + frameHalf};
        g.iconInnerRect = Rect{frameLeft + M::kPinIconFramePad, midY - innerHalf,
                               frameRight - M::kPinIconFramePad, midY + innerHalf};

        g.glyphCenter = Vec2{39.0f, midY};

        if (showLabel && rowRect.max.x > 50.0f) {
            g.labelRect = Rect{48.0f, rowRect.min.y + 1.0f, rowRect.max.x - 4.0f, rowRect.max.y - 1.0f};
        }

        // Generous hit box covering socket overhang through icon/glyph (or full row in Detailed)
        g.hitRect = Rect{
            -M::kPinSocketRadius - 2.0f,
            rowRect.min.y,
            rowRect.max.x,
            rowRect.max.y
        };
    } else {
        // Exact mirror on right edge
        g.socketCenter = Vec2{cardWidth, midY};
        const float accentRight = cardWidth - 5.5f;
        const float accentLeft = accentRight - M::kPinAccentWidth;
        g.accentRect = Rect{accentLeft, midY - accentHalfH, accentRight, midY + accentHalfH};

        const float frameRight = cardWidth - 9.5f;
        const float frameLeft = frameRight - M::kPinIconOuterSize;
        g.iconFrameRect = Rect{frameLeft, midY - frameHalf, frameRight, midY + frameHalf};
        g.iconInnerRect = Rect{frameLeft + M::kPinIconFramePad, midY - innerHalf,
                               frameRight - M::kPinIconFramePad, midY + innerHalf};

        g.glyphCenter = Vec2{cardWidth - 39.0f, midY};

        if (showLabel && (cardWidth - 48.0f) > rowRect.min.x + 2.0f) {
            g.labelRect = Rect{rowRect.min.x + 4.0f, rowRect.min.y + 1.0f, cardWidth - 48.0f, rowRect.max.y - 1.0f};
        }

        g.hitRect = Rect{
            rowRect.min.x,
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

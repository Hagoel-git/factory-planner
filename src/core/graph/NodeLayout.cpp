#include "core/graph/NodeLayout.h"

#include <algorithm>
#include <cmath>
#include <cstddef>

namespace {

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

} // namespace

NodeLayout computeNodeLayout(const Node& node,
                             const gamedata::GamePackage& pkg,
                             NodeDensity density,
                             const gamedata::NodeEval* eval) {
    using M = NodeLayoutMetrics;

    NodeLayout layout;
    layout.outsideLabelGutter = M::kOutsideLabelGutter;
    layout.showHeader = (density != NodeDensity::Minimal);
    layout.showBodyExtras = (density != NodeDensity::Minimal);
    layout.showResourceNames = (density == NodeDensity::Detailed);

    size_t visibleInputs = 0;
    size_t visibleOutputs = 0;
    if (eval) {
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

    const gamedata::Recipe* recipe = pkg.findRecipe(node.selected_recipe_key);
    const gamedata::Profile* profile = resolveNodeProfile(pkg, node);

    size_t bodyParamCount = 0;
    size_t bodyMetricCount = 0;
    size_t setupRowCount = 0;
    bool hasStatusRow = false;

    if (layout.showBodyExtras) {
        if (node.is_unresolved || node.muted) {
            hasStatusRow = true;
        } else if (eval && eval->status != gamedata::EvalStatus::OK) {
            hasStatusRow = true;
        }

        if (profile) {
            for (const std::string& pid : profile->params) {
                const gamedata::ParameterDef* pdef = pkg.findParameter(pid);
                if (!pdef || pdef->ui.placement != gamedata::UiPlacement::Body) {
                    continue;
                }
                bool visible = true;
                if (eval) {
                    auto it = eval->param_ui.find(pid);
                    if (it != eval->param_ui.end()) {
                        visible = it->second.visible;
                    }
                }
                if (visible) {
                    ++bodyParamCount;
                }
            }
        }

        const bool metricsAllowed = !node.is_unresolved &&
            (!eval || (eval->status != gamedata::EvalStatus::BLOCKED &&
                       eval->status != gamedata::EvalStatus::ERROR));
        if (metricsAllowed) {
            for (const auto& mdef : pkg.metrics) {
                if (metricHasBodyDisplay(mdef)) {
                    ++bodyMetricCount;
                }
            }
        }

        if (recipe) {
            setupRowCount = recipe->setup.size();
        }
    }

    const bool hasDetailedMachineSubtitle = (density == NodeDensity::Detailed);
    const size_t extraBodyRows =
        (hasDetailedMachineSubtitle ? 1u : 0u) +
        (hasStatusRow ? 1u : 0u) +
        setupRowCount +
        bodyMetricCount +
        bodyParamCount;

    const float pinColWidth = layout.showResourceNames ? M::kPinColWidthDetailed : M::kPinColWidthCompact;
    const float leftWidth = (visibleInputs > 0) ? pinColWidth : 0.0f;
    const float rightWidth = (visibleOutputs > 0) ? pinColWidth : 0.0f;
    const float middleWidth = (bodyParamCount > 0 || bodyMetricCount > 0 || setupRowCount > 0 || hasDetailedMachineSubtitle)
        ? M::kMiddleBodyWidth
        : M::kMiddleMinWidth;

    auto columnHeightForRows = [](size_t count, float rowH, float spacing) -> float {
        if (count == 0) return 0.0f;
        return static_cast<float>(count) * rowH + static_cast<float>(count - 1) * spacing;
    };

    const float inputsHeight = columnHeightForRows(visibleInputs, M::kPinRowHeight, M::kPinRowSpacing);
    const float outputsHeight = columnHeightForRows(visibleOutputs, M::kPinRowHeight, M::kPinRowSpacing);

    float middleHeight = M::kMachineIconSize + M::kBodyRowSpacing + M::kMachineCountHeight;
    if (extraBodyRows > 0) {
        middleHeight += M::kBodyRowSpacing + columnHeightForRows(extraBodyRows, M::kBodyRowHeight, M::kBodyRowSpacing);
    }

    const float bodyHeight = std::max({inputsHeight, middleHeight, outputsHeight, M::kMachineIconSize});

    float bodyWidth = middleWidth;
    if (leftWidth > 0.0f) {
        bodyWidth += leftWidth + M::kColumnGap;
    }
    if (rightWidth > 0.0f) {
        bodyWidth += rightWidth + M::kColumnGap;
    }

    const float totalWidth = std::ceil(M::kPaddingX * 2.0f + bodyWidth);
    const float headerBand = layout.showHeader ? (M::kHeaderHeight + M::kHeaderGap) : 0.0f;
    const float totalHeight = std::ceil(M::kPaddingY * 2.0f + headerBand + bodyHeight);

    layout.size = Vec2{totalWidth, totalHeight};

    float cursorY = M::kPaddingY;
    if (layout.showHeader) {
        layout.headerRect = Rect{M::kPaddingX, cursorY, totalWidth - M::kPaddingX, cursorY + M::kHeaderHeight};
        cursorY += headerBand;
    }

    const float bodyTop = cursorY;
    const float bodyBottom = bodyTop + bodyHeight;
    float cursorX = M::kPaddingX;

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
        midY += M::kMachineCountHeight + M::kBodyRowSpacing;

        layout.bodyRowRects.reserve(extraBodyRows);
        for (size_t i = 0; i < extraBodyRows; ++i) {
            layout.bodyRowRects.emplace_back(cursorX, midY, cursorX + middleWidth, midY + M::kBodyRowHeight);
            midY += M::kBodyRowHeight + M::kBodyRowSpacing;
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

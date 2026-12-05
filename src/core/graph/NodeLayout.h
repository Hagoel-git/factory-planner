#ifndef NODELAYOUT_H
#define NODELAYOUT_H

#include <vector>

#include "core/data/GameDataV4.h"
#include "core/data/NodeEvaluator.h"
#include "core/graph/GraphMath.h"
#include "core/graph/Node.h"

enum class NodeDensity {
    Minimal,
    Default,
    Detailed
};

struct NodeLayoutMetrics {
    static constexpr float kLayoutEm = 16.0f;
    static constexpr float kOutsideLabelGutter = 72.0f;
    static constexpr float kPaddingX = 6.0f;
    static constexpr float kPaddingY = 6.0f;
    static constexpr float kHeaderHeight = 1.5f * kLayoutEm;        // 24
    static constexpr float kHeaderGap = 4.0f;
    static constexpr float kPinRowHeight = 1.5f * kLayoutEm;        // 24
    static constexpr float kPinRowSpacing = 2.0f;
    static constexpr float kPinIconSize = 1.25f * kLayoutEm;        // 20
    static constexpr float kPinColWidthCompact = 2.25f * kLayoutEm; // 36
    static constexpr float kPinColWidthDetailed = 8.5f * kLayoutEm; // 136
    static constexpr float kMachineIconSize = 2.0f * kLayoutEm;     // 32
    static constexpr float kMachineCountHeight = 1.125f * kLayoutEm;// 18
    static constexpr float kMiddleMinWidth = 4.5f * kLayoutEm;      // 72
    static constexpr float kMiddleBodyWidth = 8.5f * kLayoutEm;     // 136
    static constexpr float kColumnGap = 6.0f;
    static constexpr float kBodyRowHeight = 1.25f * kLayoutEm;      // 20
    static constexpr float kBodyRowSpacing = 3.0f;
};

struct NodeLayout {
    Vec2 size{0.0f, 0.0f};
    Rect headerRect;
    Rect leftColumnRect;
    Rect middleColumnRect;
    Rect rightColumnRect;
    Rect machineIconRect;
    Rect machineCountRect;
    std::vector<Rect> inputPinRects;
    std::vector<Rect> outputPinRects;
    std::vector<Rect> bodyRowRects;
    float outsideLabelGutter = NodeLayoutMetrics::kOutsideLabelGutter;
    bool showHeader = false;
    bool showBodyExtras = false;
    bool showResourceNames = false;
};

NodeLayout computeNodeLayout(const Node& node,
                             const gamedata::GamePackage& pkg,
                             NodeDensity density = NodeDensity::Default,
                             const gamedata::NodeEval* eval = nullptr);

#endif // NODELAYOUT_H

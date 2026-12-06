#define IMGUI_DEFINE_MATH_OPERATORS
#include "editor/widgets/VectorIcons.h"

#include <algorithm>
#include <cmath>

namespace ui_icons {

namespace {
constexpr float kPi = 3.14159265358979323846f;
} // namespace

void drawCheckmark(ImDrawList* dl, ImVec2 center, float size, ImU32 color, float thickness) {
    if (!dl || size <= 0.0f) return;
    const float r = size * 0.5f;
    const ImVec2 p0(center.x - r * 0.72f, center.y + r * 0.05f);
    const ImVec2 p1(center.x - r * 0.16f, center.y + r * 0.62f);
    const ImVec2 p2(center.x + r * 0.78f, center.y - r * 0.58f);
    dl->AddLine(p0, p1, color, thickness);
    dl->AddLine(p1, p2, color, thickness);
}

void drawWarningTriangle(ImDrawList* dl, ImVec2 center, float size, ImU32 color, float thickness) {
    if (!dl || size <= 0.0f) return;
    const float r = size * 0.5f;
    const ImVec2 top(center.x, center.y - r * 0.85f);
    const ImVec2 left(center.x - r * 0.90f, center.y + r * 0.75f);
    const ImVec2 right(center.x + r * 0.90f, center.y + r * 0.75f);
    dl->AddTriangle(top, right, left, color, thickness);
    // Exclamation mark inside triangle
    const float barThick = std::max(1.2f, thickness * 0.95f);
    dl->AddLine(ImVec2(center.x, center.y - r * 0.28f),
                ImVec2(center.x, center.y + r * 0.24f),
                color, barThick);
    dl->AddCircleFilled(ImVec2(center.x, center.y + r * 0.50f),
                        std::max(0.9f, size * 0.07f), color, 8);
}

void drawErrorCircle(ImDrawList* dl, ImVec2 center, float size, ImU32 color) {
    if (!dl || size <= 0.0f) return;
    const float r = size * 0.45f;
    const float stroke = std::max(1.3f, size * 0.11f);
    dl->AddCircle(center, r, color, 16, stroke);
    const float d = r * 0.46f;
    dl->AddLine(ImVec2(center.x - d, center.y - d), ImVec2(center.x + d, center.y + d), color, stroke);
    dl->AddLine(ImVec2(center.x + d, center.y - d), ImVec2(center.x - d, center.y + d), color, stroke);
}

void drawBottleneckGlyph(ImDrawList* dl, ImVec2 center, float size, ImU32 color) {
    if (!dl || size <= 0.0f) return;
    const float r = size * 0.46f;
    const float stroke = std::max(1.3f, size * 0.11f);
    const ImVec2 top(center.x, center.y - r);
    const ImVec2 right(center.x + r, center.y);
    const ImVec2 bottom(center.x, center.y + r);
    const ImVec2 left(center.x - r, center.y);
    dl->AddQuad(top, right, bottom, left, color, stroke);
    dl->AddLine(ImVec2(center.x, center.y - r * 0.45f),
                ImVec2(center.x, center.y + r * 0.12f),
                color, stroke);
    dl->AddCircleFilled(ImVec2(center.x, center.y + r * 0.42f),
                        std::max(0.9f, size * 0.075f), color, 8);
}

void drawStar(ImDrawList* dl, ImVec2 center, float radius, ImU32 color, bool filled, float thickness) {
    if (!dl || radius <= 0.0f) return;
    constexpr int kPoints = 10;
    ImVec2 pts[kPoints];
    const float innerRadius = radius * 0.44f;
    for (int i = 0; i < kPoints; ++i) {
        const float angle = -kPi * 0.5f + static_cast<float>(i) * (kPi / 5.0f);
        const float rad = (i % 2 == 0) ? radius : innerRadius;
        pts[i] = ImVec2(center.x + std::cos(angle) * rad,
                        center.y + std::sin(angle) * rad);
    }
    if (filled) {
        // Star polygon is non-convex: draw center pentagon + 5 outer triangles for exact rasterization.
        ImVec2 innerPent[5];
        for (int i = 0; i < 5; ++i) {
            innerPent[i] = pts[i * 2 + 1];
        }
        dl->AddConvexPolyFilled(innerPent, 5, color);
        for (int i = 0; i < 5; ++i) {
            const ImVec2 tip = pts[i * 2];
            const ImVec2 prevInner = pts[(i * 2 + kPoints - 1) % kPoints];
            const ImVec2 nextInner = pts[(i * 2 + 1) % kPoints];
            dl->AddTriangleFilled(tip, nextInner, prevInner, color);
        }
    } else {
        dl->AddPolyline(pts, kPoints, color, ImDrawFlags_Closed, thickness);
    }
}

void drawCloseCross(ImDrawList* dl, ImVec2 center, float size, ImU32 color, float thickness) {
    if (!dl || size <= 0.0f) return;
    const float r = size * 0.36f;
    dl->AddLine(ImVec2(center.x - r, center.y - r), ImVec2(center.x + r, center.y + r), color, thickness);
    dl->AddLine(ImVec2(center.x + r, center.y - r), ImVec2(center.x - r, center.y + r), color, thickness);
}

void drawChevron(ImDrawList* dl, ImVec2 center, float size, ImU32 color, ChevronDir dir, float thickness) {
    if (!dl || size <= 0.0f) return;
    const float h = size * 0.36f;
    const float w = size * 0.24f;
    ImVec2 p0, p1, p2;
    switch (dir) {
        case ChevronDir::Right:
            p0 = ImVec2(center.x - w, center.y - h);
            p1 = ImVec2(center.x + w, center.y);
            p2 = ImVec2(center.x - w, center.y + h);
            break;
        case ChevronDir::Left:
            p0 = ImVec2(center.x + w, center.y - h);
            p1 = ImVec2(center.x - w, center.y);
            p2 = ImVec2(center.x + w, center.y + h);
            break;
        case ChevronDir::Down:
            p0 = ImVec2(center.x - h, center.y - w);
            p1 = ImVec2(center.x, center.y + w);
            p2 = ImVec2(center.x + h, center.y - w);
            break;
        case ChevronDir::Up:
            p0 = ImVec2(center.x - h, center.y + w);
            p1 = ImVec2(center.x, center.y - w);
            p2 = ImVec2(center.x + h, center.y + w);
            break;
    }
    dl->AddLine(p0, p1, color, thickness);
    dl->AddLine(p1, p2, color, thickness);
}

void drawSearchMagnifier(ImDrawList* dl, ImVec2 center, float size, ImU32 color, float thickness) {
    if (!dl || size <= 0.0f) return;
    const float r = size * 0.30f;
    const ImVec2 circleCenter(center.x - size * 0.10f, center.y - size * 0.10f);
    dl->AddCircle(circleCenter, r, color, 14, thickness);
    const float diag = r * 0.72f;
    const ImVec2 handleStart(circleCenter.x + diag, circleCenter.y + diag);
    const ImVec2 handleEnd(center.x + size * 0.42f, center.y + size * 0.42f);
    dl->AddLine(handleStart, handleEnd, color, thickness * 1.15f);
}

void drawMuteGlyph(ImDrawList* dl, ImVec2 center, float size, ImU32 color, bool muted, float thickness) {
    if (!dl || size <= 0.0f) return;
    const float r = size * 0.38f;
    dl->AddCircle(center, r, color, 16, thickness);
    if (muted) {
        // Diagonal slash through circle to indicate muted/disabled state
        const float d = r * 0.72f;
        dl->AddLine(ImVec2(center.x - d, center.y + d),
                    ImVec2(center.x + d, center.y - d),
                    color, thickness * 1.1f);
    } else {
        // Inner active dot / power symbol
        dl->AddCircleFilled(center, r * 0.38f, color, 12);
    }
}

void drawStatusDot(ImDrawList* dl, ImVec2 center, float radius, ImU32 color) {
    if (!dl || radius <= 0.0f) return;
    dl->AddCircleFilled(center, radius, color, 12);
}

namespace {

bool drawChromeIconButtonBase(const char* id, float buttonSize, ImVec2& outCenter) {
    const float sz = std::max(14.0f, buttonSize);
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    const bool clicked = ImGui::InvisibleButton(id, ImVec2(sz, sz));
    const bool hovered = ImGui::IsItemHovered();
    const bool held = ImGui::IsItemActive();

    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (dl && (hovered || held)) {
        const ImU32 bg = ImGui::GetColorU32(held ? ImGuiCol_ButtonActive : ImGuiCol_ButtonHovered);
        dl->AddRectFilled(pos, ImVec2(pos.x + sz, pos.y + sz), bg, ImGui::GetStyle().FrameRounding);
    }
    outCenter = ImVec2(pos.x + sz * 0.5f, pos.y + sz * 0.5f);
    return clicked;
}

} // namespace

bool starToggleButton(const char* id, bool active, float buttonSize, ImU32 activeColor, ImU32 inactiveColor) {
    ImVec2 center;
    const bool clicked = drawChromeIconButtonBase(id, buttonSize, center);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (dl) {
        const float radius = std::max(4.5f, buttonSize * 0.34f);
        drawStar(dl, center, radius, active ? activeColor : inactiveColor, active, 1.3f);
    }
    return clicked;
}

bool closeIconButton(const char* id, float buttonSize, ImU32 color) {
    ImVec2 center;
    const bool clicked = drawChromeIconButtonBase(id, buttonSize, center);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (dl) {
        drawCloseCross(dl, center, buttonSize * 0.62f, color, 1.5f);
    }
    return clicked;
}

bool muteToggleButton(const char* id, bool muted, float buttonSize, ImU32 mutedColor, ImU32 activeColor) {
    ImVec2 center;
    const bool clicked = drawChromeIconButtonBase(id, buttonSize, center);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (dl) {
        drawMuteGlyph(dl, center, buttonSize * 0.72f, muted ? mutedColor : activeColor, muted, 1.4f);
    }
    return clicked;
}

} // namespace ui_icons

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
    // Exclamation mark inside triangle (use AddRectFilled so center X matches AddTriangle/AddCircleFilled
    // without ImDrawList::AddLine's +0.5px offset).
    const float halfBar = std::max(0.6f, thickness * 0.48f);
    dl->AddRectFilled(ImVec2(center.x - halfBar, center.y - r * 0.28f),
                      ImVec2(center.x + halfBar, center.y + r * 0.24f),
                      color);
    dl->AddCircleFilled(ImVec2(center.x, center.y + r * 0.50f),
                        std::max(0.9f, size * 0.07f), color, 8);
}

void drawErrorCircle(ImDrawList* dl, ImVec2 center, float size, ImU32 color) {
    if (!dl || size <= 0.0f) return;
    const float r = size * 0.45f;
    const float stroke = std::max(1.3f, size * 0.11f);
    dl->AddCircle(center, r, color, 16, stroke);
    const float d = r * 0.46f;
    // Use AddPolyline (no +0.5px AddLine offset) so the cross is centered cleanly inside AddCircle.
    const ImVec2 diag1[2] = { ImVec2(center.x - d, center.y - d), ImVec2(center.x + d, center.y + d) };
    const ImVec2 diag2[2] = { ImVec2(center.x + d, center.y - d), ImVec2(center.x - d, center.y + d) };
    dl->AddPolyline(diag1, 2, color, ImDrawFlags_None, stroke);
    dl->AddPolyline(diag2, 2, color, ImDrawFlags_None, stroke);
}

void drawInfoCircle(ImDrawList* dl, ImVec2 center, float size, ImU32 color) {
    if (!dl || size <= 0.0f) return;
    const float r = size * 0.45f;
    const float stroke = std::max(1.3f, size * 0.11f);
    dl->AddCircle(center, r, color, 16, stroke);
    // Top dot of 'i'
    dl->AddCircleFilled(ImVec2(center.x, center.y - r * 0.40f),
                        std::max(0.95f, size * 0.075f), color, 8);
    // Vertical stem of 'i'
    const float halfStem = std::max(0.6f, stroke * 0.48f);
    dl->AddRectFilled(ImVec2(center.x - halfStem, center.y - r * 0.10f),
                      ImVec2(center.x + halfStem, center.y + r * 0.48f), color);
}

void drawBell(ImDrawList* dl, ImVec2 center, float size, ImU32 color, bool filled, float thickness) {
    if (!dl || size <= 0.0f) return;
    const float r = size * 0.46f;
    const float stroke = std::max(1.2f, thickness);

    // Top handle / loop nub
    dl->AddCircleFilled(ImVec2(center.x, center.y - r * 0.86f),
                        std::max(0.9f, size * 0.075f), color, 8);

    // Bell body silhouette (dome + flared skirt)
    const float topY = center.y - r * 0.72f;
    const float midY = center.y + r * 0.16f;
    const float rimY = center.y + r * 0.56f;
    const float domeW = r * 0.56f;
    const float rimW = r * 0.82f;

    const ImVec2 bodyPts[9] = {
        ImVec2(center.x - rimW,           rimY),
        ImVec2(center.x - domeW * 1.02f,  midY),
        ImVec2(center.x - domeW,          center.y - r * 0.30f),
        ImVec2(center.x - domeW * 0.58f,  topY + r * 0.10f),
        ImVec2(center.x,                  topY),
        ImVec2(center.x + domeW * 0.58f,  topY + r * 0.10f),
        ImVec2(center.x + domeW,          center.y - r * 0.30f),
        ImVec2(center.x + domeW * 1.02f,  midY),
        ImVec2(center.x + rimW,           rimY)
    };

    if (filled) {
        // Split into convex upper dome + lower flared trapezoid for exact fill
        const ImVec2 upperPts[7] = {
            bodyPts[1], bodyPts[2], bodyPts[3], bodyPts[4], bodyPts[5], bodyPts[6], bodyPts[7]
        };
        dl->AddConvexPolyFilled(upperPts, 7, color);
        const ImVec2 lowerPts[4] = { bodyPts[0], bodyPts[1], bodyPts[7], bodyPts[8] };
        dl->AddConvexPolyFilled(lowerPts, 4, color);
    } else {
        dl->AddPolyline(bodyPts, 9, color, ImDrawFlags_Closed, stroke);
    }

    // Clapper beneath the rim
    const float clapperR = std::max(1.1f, r * 0.24f);
    dl->AddCircleFilled(ImVec2(center.x, rimY + clapperR * 0.92f), clapperR, color, 10);
}

void drawSpinner(ImDrawList* dl, ImVec2 center, float radius, ImU32 color, float angleRad, float thickness) {
    if (!dl || radius <= 0.0f) return;
    const float stroke = std::max(1.2f, thickness);
    dl->PathClear();
    dl->PathArcTo(center, radius, angleRad, angleRad + 1.5f * kPi, 24);
    dl->PathStroke(color, ImDrawFlags_None, stroke);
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

void drawPinSocket(ImDrawList* dl, ImVec2 center, float radius, PinSocketShape shape,
                   ImU32 color, ImU32 bgFill, float thickness) {
    if (!dl || radius <= 0.0f) return;
    switch (shape) {
        case PinSocketShape::HollowDiamond: {
            const float d = radius * 1.15f;
            const ImVec2 pts[4] = {
                ImVec2(center.x, center.y - d),
                ImVec2(center.x + d, center.y),
                ImVec2(center.x, center.y + d),
                ImVec2(center.x - d, center.y)
            };
            dl->AddConvexPolyFilled(pts, 4, bgFill);
            dl->AddPolyline(pts, 4, color, ImDrawFlags_Closed, thickness);
            break;
        }
        case PinSocketShape::HollowCircle: {
            dl->AddCircleFilled(center, radius, bgFill, 16);
            dl->AddCircle(center, radius, color, 16, thickness);
            break;
        }
        case PinSocketShape::DoubleRingCircle: {
            dl->AddCircleFilled(center, radius * 1.25f, bgFill, 16);
            dl->AddCircle(center, radius * 1.25f, color, 16, std::max(1.2f, thickness * 0.85f));
            dl->AddCircleFilled(center, radius * 0.62f, color, 14);
            break;
        }
        case PinSocketShape::FilledCircle:
        default: {
            dl->AddCircleFilled(center, radius, color, 16);
            break;
        }
    }
}

void drawConstraintGlyph(ImDrawList* dl, ImVec2 center, float size, ConstraintGlyphKind kind,
                         ImU32 color, bool bottlenecked, ImU32 bottleneckRingColor) {
    if (!dl || size <= 0.0f || kind == ConstraintGlyphKind::None) return;
    const float r = size * 0.42f;
    const float stroke = std::max(1.25f, size * 0.11f);

    if (bottlenecked && bottleneckRingColor != 0 && kind != ConstraintGlyphKind::Error) {
        // Outer high-contrast double-ring indicating an unmet bottlenecked goal (REV-5)
        dl->AddCircle(center, r * 1.32f, bottleneckRingColor, 24, std::max(1.25f, stroke));
    }

    switch (kind) {
        case ConstraintGlyphKind::Target: {
            // Bullseye / crosshair circle: use AddRectFilled for cardinal ticks so they share exact
            // floating-point center alignment with AddCircle (avoiding ImDrawList::AddLine's +0.5px offset).
            dl->AddCircle(center, r * 0.86f, color, 24, stroke);
            dl->AddCircleFilled(center, std::max(1.35f, r * 0.34f), color, 16);
            const float tickIn = r * 0.66f;
            const float tickOut = r * 1.16f;
            const float halfT = std::max(0.55f, stroke * 0.45f);
            dl->AddRectFilled(ImVec2(center.x - tickOut, center.y - halfT),
                              ImVec2(center.x - tickIn, center.y + halfT), color);
            dl->AddRectFilled(ImVec2(center.x + tickIn, center.y - halfT),
                              ImVec2(center.x + tickOut, center.y + halfT), color);
            dl->AddRectFilled(ImVec2(center.x - halfT, center.y - tickOut),
                              ImVec2(center.x + halfT, center.y - tickIn), color);
            dl->AddRectFilled(ImVec2(center.x - halfT, center.y + tickIn),
                              ImVec2(center.x + halfT, center.y + tickOut), color);
            break;
        }
        case ConstraintGlyphKind::Limit: {
            // Horizontal ceiling bar with upward arrow pointing to cap (AddRectFilled for exact alignment)
            const float halfBarT = std::max(0.65f, stroke * 0.55f);
            const float halfShaftT = std::max(0.55f, stroke * 0.45f);
            const float barY = center.y - r * 0.64f;
            dl->AddRectFilled(ImVec2(center.x - r * 0.84f, barY - halfBarT),
                              ImVec2(center.x + r * 0.84f, barY + halfBarT), color);
            const float arrowTop = barY + halfBarT + 1.0f;
            const float arrowBot = center.y + r * 0.84f;
            dl->AddRectFilled(ImVec2(center.x - halfShaftT, arrowTop),
                              ImVec2(center.x + halfShaftT, arrowBot), color);
            const float headW = r * 0.48f;
            const float headY = arrowTop + r * 0.48f;
            const ImVec2 tip(center.x, arrowTop);
            const ImVec2 headPts[3] = {
                ImVec2(center.x - headW, headY),
                tip,
                ImVec2(center.x + headW, headY)
            };
            dl->AddPolyline(headPts, 3, color, ImDrawFlags_None, stroke);
            break;
        }
        case ConstraintGlyphKind::Push: {
            // Double forward chevron (>>) using AddPolyline (no +0.5px AddLine offset)
            const float dx = r * 0.42f;
            const float h = r * 0.64f;
            const float w = r * 0.46f;
            for (int i = 0; i < 2; ++i) {
                const float cx = center.x + (i == 0 ? -dx : dx);
                const ImVec2 pts[3] = {
                    ImVec2(cx - w * 0.5f, center.y - h),
                    ImVec2(cx + w * 0.5f, center.y),
                    ImVec2(cx - w * 0.5f, center.y + h)
                };
                dl->AddPolyline(pts, 3, color, ImDrawFlags_None, stroke);
            }
            break;
        }
        case ConstraintGlyphKind::Error: {
            drawErrorCircle(dl, center, size * 0.96f, color);
            break;
        }
        case ConstraintGlyphKind::None:
            break;
    }
}

void drawTerminalDirectionGlyph(ImDrawList* dl, ImVec2 center, float size, bool isSource,
                                ImU32 color, float thickness) {
    if (!dl || size <= 0.0f) return;
    const float r = size * 0.42f;
    const float barX = isSource ? (center.x - r * 0.78f) : (center.x + r * 0.78f);
    // Vertical boundary bar
    dl->AddLine(ImVec2(barX, center.y - r * 0.72f), ImVec2(barX, center.y + r * 0.72f), color, thickness * 1.1f);
    // Horizontal shaft + right-pointing arrow head (left-to-right flow: |-> for Import, ->| for Export)
    const float shaftStart = isSource ? (barX + thickness * 1.4f) : (center.x - r * 0.85f);
    const float shaftEnd   = isSource ? (center.x + r * 0.85f) : (barX - thickness * 1.4f);
    dl->AddLine(ImVec2(shaftStart, center.y), ImVec2(shaftEnd, center.y), color, thickness);
    const float headLen = r * 0.48f;
    const float headH = r * 0.48f;
    dl->AddLine(ImVec2(shaftEnd - headLen, center.y - headH), ImVec2(shaftEnd, center.y), color, thickness);
    dl->AddLine(ImVec2(shaftEnd - headLen, center.y + headH), ImVec2(shaftEnd, center.y), color, thickness);
}

void drawSubgraphGlyph(ImDrawList* dl, ImVec2 center, float size, ImU32 color, float thickness) {
    if (!dl || size <= 0.0f) return;
    const float r = size * 0.44f;
    const float stroke = std::max(1.2f, thickness);
    const float offset = std::max(2.0f, size * 0.16f);
    const float rounding = std::max(1.5f, size * 0.12f);

    // Front container rectangle (slightly shifted up-left)
    const ImVec2 fMin(center.x - r, center.y - r);
    const ImVec2 fMax(center.x + r - offset, center.y + r - offset);
    dl->AddRect(fMin, fMax, color, rounding, 0, stroke);

    // Subtle header divider inside front card when large enough to read cleanly
    if (size >= 18.0f) {
        const float hdrY = fMin.y + (fMax.y - fMin.y) * 0.30f;
        dl->AddLine(ImVec2(fMin.x + 1.0f, hdrY), ImVec2(fMax.x - 1.0f, hdrY), color, std::max(1.0f, stroke * 0.8f));
    }

    // Offset stacked back-card L-edge (bottom + right)
    const ImVec2 bMax(center.x + r, center.y + r);
    const ImVec2 bLeft(fMin.x + offset, bMax.y);
    const ImVec2 bTop(bMax.x, fMin.y + offset);
    const ImVec2 stackPts[3] = { bLeft, bMax, bTop };
    dl->AddPolyline(stackPts, 3, color, ImDrawFlags_None, stroke);
}

void drawPortalDirectionGlyph(ImDrawList* dl, ImVec2 center, float size, bool isIncoming,
                              ImU32 color, float thickness) {
    if (!dl || size <= 0.0f) return;
    const float r = size * 0.44f;
    const float stroke = std::max(1.2f, thickness);
    const float bracketH = r * 0.72f;
    const float serifW = r * 0.34f;
    const float headLen = r * 0.42f;
    const float headH = r * 0.42f;

    if (isIncoming) {
        // Incoming portal: ->[ (arrow entering from left into right-opening portal bracket)
        const float gateX = center.x + r * 0.46f;
        const ImVec2 bracketPts[4] = {
            ImVec2(gateX + serifW, center.y - bracketH),
            ImVec2(gateX,          center.y - bracketH),
            ImVec2(gateX,          center.y + bracketH),
            ImVec2(gateX + serifW, center.y + bracketH)
        };
        dl->AddPolyline(bracketPts, 4, color, ImDrawFlags_None, stroke * 1.05f);

        const float shaftStart = center.x - r * 0.88f;
        const float shaftEnd = gateX - stroke * 1.4f;
        dl->AddLine(ImVec2(shaftStart, center.y), ImVec2(shaftEnd, center.y), color, stroke);
        dl->AddLine(ImVec2(shaftEnd - headLen, center.y - headH), ImVec2(shaftEnd, center.y), color, stroke);
        dl->AddLine(ImVec2(shaftEnd - headLen, center.y + headH), ImVec2(shaftEnd, center.y), color, stroke);
    } else {
        // Outgoing portal: ]-> (left-opening portal bracket with arrow exiting right)
        const float gateX = center.x - r * 0.46f;
        const ImVec2 bracketPts[4] = {
            ImVec2(gateX - serifW, center.y - bracketH),
            ImVec2(gateX,          center.y - bracketH),
            ImVec2(gateX,          center.y + bracketH),
            ImVec2(gateX - serifW, center.y + bracketH)
        };
        dl->AddPolyline(bracketPts, 4, color, ImDrawFlags_None, stroke * 1.05f);

        const float shaftStart = gateX + stroke * 1.4f;
        const float shaftEnd = center.x + r * 0.88f;
        dl->AddLine(ImVec2(shaftStart, center.y), ImVec2(shaftEnd, center.y), color, stroke);
        dl->AddLine(ImVec2(shaftEnd - headLen, center.y - headH), ImVec2(shaftEnd, center.y), color, stroke);
        dl->AddLine(ImVec2(shaftEnd - headLen, center.y + headH), ImVec2(shaftEnd, center.y), color, stroke);
    }
}

void drawDashedRoundedRect(ImDrawList* dl, ImVec2 min, ImVec2 max, ImU32 color,
                           float rounding, float thickness, float dashLen, float gapLen) {
    if (!dl || max.x <= min.x || max.y <= min.y) return;
    const float w = max.x - min.x;
    const float h = max.y - min.y;
    const float r = std::clamp(rounding, 0.0f, std::min(w, h) * 0.5f);
    const float dash = std::max(1.0f, dashLen);
    const float gap = std::max(1.0f, gapLen);
    const float stride = dash + gap;

    auto drawDashedSegment = [&](ImVec2 a, ImVec2 b) {
        const float dx = b.x - a.x;
        const float dy = b.y - a.y;
        const float len = std::hypot(dx, dy);
        if (len <= 0.5f) return;
        const float ux = dx / len;
        const float uy = dy / len;
        for (float t = 0.0f; t < len; t += stride) {
            const float tEnd = std::min(len, t + dash);
            dl->AddLine(ImVec2(a.x + ux * t, a.y + uy * t),
                        ImVec2(a.x + ux * tEnd, a.y + uy * tEnd),
                        color, thickness);
        }
    };

    // Straight dashed edges inset by corner rounding
    drawDashedSegment(ImVec2(min.x + r, min.y), ImVec2(max.x - r, min.y)); // Top
    drawDashedSegment(ImVec2(max.x, min.y + r), ImVec2(max.x, max.y - r)); // Right
    drawDashedSegment(ImVec2(max.x - r, max.y), ImVec2(min.x + r, max.y)); // Bottom
    drawDashedSegment(ImVec2(min.x, max.y - r), ImVec2(min.x, min.y + r)); // Left

    // Crisp corner quarter-arcs
    if (r > 0.5f) {
        constexpr int kCornerSegs = 4;
        auto drawArc = [&](ImVec2 c, float a0, float a1) {
            ImVec2 pts[kCornerSegs + 1];
            for (int i = 0; i <= kCornerSegs; ++i) {
                const float ang = a0 + (a1 - a0) * (static_cast<float>(i) / static_cast<float>(kCornerSegs));
                pts[i] = ImVec2(c.x + std::cos(ang) * r, c.y + std::sin(ang) * r);
            }
            dl->AddPolyline(pts, kCornerSegs + 1, color, ImDrawFlags_None, thickness);
        };
        drawArc(ImVec2(min.x + r, min.y + r), kPi,         1.5f * kPi);
        drawArc(ImVec2(max.x - r, min.y + r), 1.5f * kPi,  2.0f * kPi);
        drawArc(ImVec2(max.x - r, max.y - r), 0.0f,        0.5f * kPi);
        drawArc(ImVec2(min.x + r, max.y - r), 0.5f * kPi,  kPi);
    }
}

bool parseHexColor(std::string_view hex, ImVec4& outColor) {
    if (hex.empty()) return false;
    if (hex.front() == '#') hex.remove_prefix(1);
    if (hex.size() != 6 && hex.size() != 8) return false;
    auto hexDigit = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    auto byteAt = [&](size_t idx) -> int {
        const int hi = hexDigit(hex[idx]);
        const int lo = hexDigit(hex[idx + 1]);
        if (hi < 0 || lo < 0) return -1;
        return (hi << 4) | lo;
    };
    const int r = byteAt(0);
    const int g = byteAt(2);
    const int b = byteAt(4);
    const int a = (hex.size() == 8) ? byteAt(6) : 255;
    if (r < 0 || g < 0 || b < 0 || a < 0) return false;
    outColor = ImVec4(
        static_cast<float>(r) / 255.0f,
        static_cast<float>(g) / 255.0f,
        static_cast<float>(b) / 255.0f,
        static_cast<float>(a) / 255.0f);
    return true;
}

ImVec4 contrastingTextColor(const ImVec4& bgColor) {
    // ITU-R BT.709 relative luma approximation for pill foreground legibility
    const float luma = 0.2126f * bgColor.x + 0.7152f * bgColor.y + 0.0722f * bgColor.z;
    return (luma > 0.52f) ? ImVec4(0.10f, 0.10f, 0.12f, 1.0f) : ImVec4(0.96f, 0.96f, 0.98f, 1.0f);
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

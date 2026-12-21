#include "core/graph/WireGeometry.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <unordered_map>

namespace wire_geom {
namespace {

constexpr float kPi = 3.14159265358979323846f;
constexpr float kEps = 1e-5f;

inline float dot(Vec2 a, Vec2 b) {
    return a.x * b.x + a.y * b.y;
}

inline float lengthSq(Vec2 v) {
    return v.x * v.x + v.y * v.y;
}

inline float length(Vec2 v) {
    return std::sqrt(lengthSq(v));
}

inline Vec2 normalizeOr(Vec2 v, Vec2 fallback) {
    const float l = length(v);
    if (l > kEps && std::isfinite(l)) {
        return {v.x / l, v.y / l};
    }
    return fallback;
}

inline Vec2 lerp(Vec2 a, Vec2 b, float t) {
    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t};
}

inline Vec2 evalCubic(Vec2 p0, Vec2 p1, Vec2 p2, Vec2 p3, float t) {
    const float u = 1.0f - t;
    const float uu = u * u;
    const float tt = t * t;
    const float b0 = uu * u;
    const float b1 = 3.0f * uu * t;
    const float b2 = 3.0f * u * tt;
    const float b3 = tt * t;
    return {
        b0 * p0.x + b1 * p1.x + b2 * p2.x + b3 * p3.x,
        b0 * p0.y + b1 * p1.y + b2 * p2.y + b3 * p3.y
    };
}

inline Vec2 evalQuad(Vec2 p0, Vec2 p1, Vec2 p2, float t) {
    const float u = 1.0f - t;
    return {
        u * u * p0.x + 2.0f * u * t * p1.x + t * t * p2.x,
        u * u * p0.y + 2.0f * u * t * p1.y + t * t * p2.y
    };
}

inline float easeLinkStrength(Vec2 a, Vec2 b, float strength) {
    const float dist = length(b - a);
    const float halfDist = dist * 0.5f;
    if (strength > kEps && halfDist < strength) {
        return strength * std::sin(kPi * 0.5f * halfDist / strength);
    }
    return std::max(0.0f, strength);
}

inline void expandRect(Rect& r, bool& hasPoint, Vec2 p) {
    if (!p.isFinite()) return;
    if (!hasPoint) {
        r.min = p;
        r.max = p;
        hasPoint = true;
    } else {
        r.min.x = std::min(r.min.x, p.x);
        r.min.y = std::min(r.min.y, p.y);
        r.max.x = std::max(r.max.x, p.x);
        r.max.y = std::max(r.max.y, p.y);
    }
}

void expandRectWithCubic1D(float p0, float p1, float p2, float p3, float& minV, float& maxV) {
    auto addVal = [&](float v) {
        minV = std::min(minV, v);
        maxV = std::max(maxV, v);
    };
    addVal(p0);
    addVal(p3);

    // Derivative of cubic Bezier is 3 * (a*t^2 + 2*b*t + c)
    const float a = -p0 + 3.0f * p1 - 3.0f * p2 + p3;
    const float b = 2.0f * (p0 - 2.0f * p1 + p2);
    const float c = p1 - p0;

    auto eval1D = [&](float t) {
        const float u = 1.0f - t;
        return u * u * u * p0 + 3.0f * u * u * t * p1 + 3.0f * u * t * t * p2 + t * t * t * p3;
    };

    if (std::abs(a) < 1e-6f) {
        if (std::abs(b) > 1e-6f) {
            const float t = -c / b;
            if (t > 0.0f && t < 1.0f) {
                addVal(eval1D(t));
            }
        }
        return;
    }

    const float disc = b * b - 4.0f * a * c;
    if (disc >= 0.0f) {
        const float s = std::sqrt(disc);
        const float t1 = (-b + s) / (2.0f * a);
        const float t2 = (-b - s) / (2.0f * a);
        if (t1 > 0.0f && t1 < 1.0f) addVal(eval1D(t1));
        if (t2 > 0.0f && t2 < 1.0f) addVal(eval1D(t2));
    }
}

void expandRectWithCubic(Rect& r, bool& hasPoint, const CubicBezierSegment& seg) {
    if (!hasPoint) {
        r.min = seg.p0;
        r.max = seg.p0;
        hasPoint = true;
    }
    expandRectWithCubic1D(seg.p0.x, seg.p1.x, seg.p2.x, seg.p3.x, r.min.x, r.max.x);
    expandRectWithCubic1D(seg.p0.y, seg.p1.y, seg.p2.y, seg.p3.y, r.min.y, r.max.y);
}

struct RawVertex {
    Vec2 pos{};
    size_t outgoingSpan = 0; // span index for the edge leaving this vertex
    bool outgoingIsStub = false;
    bool preserveSplit = false; // keep vertex as span boundary even if collinear
};

void buildRoundedPolyline(
    const std::vector<RawVertex>& rawIn,
    float cornerRadius,
    int arcSubdivisions,
    WirePath& outPath) {
    // 1. Deduplicate consecutive coincident points
    std::vector<RawVertex> verts;
    verts.reserve(rawIn.size());
    for (const auto& rv : rawIn) {
        if (!rv.pos.isFinite()) continue;
        if (!verts.empty() && lengthSq(rv.pos - verts.back().pos) < 1e-4f) {
            // Merge metadata: preserve split flag and update outgoing edge to the later vertex
            verts.back().outgoingSpan = rv.outgoingSpan;
            verts.back().outgoingIsStub = rv.outgoingIsStub;
            verts.back().preserveSplit = verts.back().preserveSplit || rv.preserveSplit;
            continue;
        }
        verts.push_back(rv);
    }

    if (verts.empty()) {
        return;
    }
    if (verts.size() == 1) {
        outPath.polyline.push_back(verts[0].pos);
        return;
    }

    // 2. Collapse strictly collinear redundant vertices that do NOT split spans or stub flags
    std::vector<RawVertex> cleaned;
    cleaned.reserve(verts.size());
    cleaned.push_back(verts[0]);
    for (size_t i = 1; i + 1 < verts.size(); ++i) {
        const RawVertex& prev = cleaned.back();
        const RawVertex& curr = verts[i];
        const RawVertex& next = verts[i + 1];

        const Vec2 v1 = curr.pos - prev.pos;
        const Vec2 v2 = next.pos - curr.pos;
        const float l1 = length(v1);
        const float l2 = length(v2);
        if (l1 > kEps && l2 > kEps && !curr.preserveSplit &&
            prev.outgoingSpan == curr.outgoingSpan &&
            prev.outgoingIsStub == curr.outgoingIsStub) {
            const Vec2 u1{v1.x / l1, v1.y / l1};
            const Vec2 u2{v2.x / l2, v2.y / l2};
            if (dot(u1, u2) > 0.9995f) {
                continue;
            }
        }
        cleaned.push_back(curr);
    }
    cleaned.push_back(verts.back());

    auto appendPoint = [&](Vec2 pt, size_t span) {
        if (!outPath.polyline.empty()) {
            if (lengthSq(pt - outPath.polyline.back()) < 1e-6f) {
                return;
            }
            outPath.edgeWaypointSpan.push_back(span);
        }
        outPath.polyline.push_back(pt);
    };

    outPath.polyline.reserve(cleaned.size() * 4);
    outPath.edgeWaypointSpan.reserve(cleaned.size() * 4);
    outPath.straightRuns.reserve(cleaned.size());

    outPath.polyline.push_back(cleaned[0].pos);

    size_t currentRunStartIdx = 0;
    bool currentRunIsStub = cleaned[0].outgoingIsStub;

    auto flushStraightRun = [&](size_t endIdx, bool isStub) {
        if (endIdx > currentRunStartIdx) {
            const float runLen = length(outPath.polyline[endIdx] - outPath.polyline[currentRunStartIdx]);
            if (runLen > 1e-3f) {
                outPath.straightRuns.push_back(WireStraightRun{
                    currentRunStartIdx, endIdx, runLen, isStub
                });
            }
        }
    };

    for (size_t i = 1; i + 1 < cleaned.size(); ++i) {
        const Vec2 pPrev = cleaned[i - 1].pos;
        const Vec2 pCurr = cleaned[i].pos;
        const Vec2 pNext = cleaned[i + 1].pos;
        const size_t inSpan = cleaned[i - 1].outgoingSpan;
        const bool inStub = cleaned[i - 1].outgoingIsStub;
        const size_t outSpan = cleaned[i].outgoingSpan;
        const bool outStub = cleaned[i].outgoingIsStub;

        const Vec2 v1 = pCurr - pPrev;
        const Vec2 v2 = pNext - pCurr;
        const float d1 = length(v1);
        const float d2 = length(v2);

        const Vec2 u1 = (d1 > kEps) ? Vec2{v1.x / d1, v1.y / d1} : Vec2{1.0f, 0.0f};
        const Vec2 u2 = (d2 > kEps) ? Vec2{v2.x / d2, v2.y / d2} : Vec2{1.0f, 0.0f};
        const float cosAngle = std::clamp(dot(u1, u2), -1.0f, 1.0f);

        // Round corner if non-collinear (angle > ~2 deg) and non-180 reversal
        const float r = std::min({cornerRadius, d1 * 0.45f, d2 * 0.45f});
        if (r > 0.5f && cosAngle < 0.999f && cosAngle > -0.999f) {
            const Vec2 cornerA = pCurr - u1 * r;
            const Vec2 cornerB = pCurr + u2 * r;

            appendPoint(cornerA, inSpan);
            const size_t arcStartIdx = outPath.polyline.size() - 1;
            flushStraightRun(arcStartIdx, inStub);

            const int steps = std::max(2, arcSubdivisions);
            for (int s = 1; s <= steps; ++s) {
                const float t = static_cast<float>(s) / static_cast<float>(steps);
                const Vec2 pt = evalQuad(cornerA, pCurr, cornerB, t);
                const size_t segSpan = (t <= 0.5f) ? inSpan : outSpan;
                appendPoint(pt, segSpan);
            }

            currentRunStartIdx = outPath.polyline.size() - 1;
            currentRunIsStub = outStub;
        } else {
            appendPoint(pCurr, inSpan);
            const size_t idx = outPath.polyline.size() - 1;
            if (cosAngle < 0.999f || inStub != outStub) {
                flushStraightRun(idx, inStub);
                currentRunStartIdx = idx;
                currentRunIsStub = outStub;
            }
        }
    }

    const size_t lastEdgeSpan = cleaned[cleaned.size() - 2].outgoingSpan;
    const bool lastEdgeStub = cleaned[cleaned.size() - 2].outgoingIsStub;
    appendPoint(cleaned.back().pos, lastEdgeSpan);
    flushStraightRun(outPath.polyline.size() - 1, currentRunIsStub || lastEdgeStub);
}

void finalizeWirePath(WirePath& path, std::span<const Vec2> waypoints) {
    path.cumulativeLengths.clear();
    path.totalLength = 0.0f;

    if (path.polyline.empty()) {
        path.bounds = Rect{};
        return;
    }

    path.cumulativeLengths.reserve(path.polyline.size());
    path.cumulativeLengths.push_back(0.0f);

    float accum = 0.0f;
    for (size_t i = 1; i < path.polyline.size(); ++i) {
        accum += length(path.polyline[i] - path.polyline[i - 1]);
        path.cumulativeLengths.push_back(accum);
    }
    path.totalLength = accum;

    Rect bounds{};
    bool hasPoint = false;
    for (const auto& seg : path.bezierSegments) {
        expandRectWithCubic(bounds, hasPoint, seg);
    }
    for (const auto& pt : path.polyline) {
        expandRect(bounds, hasPoint, pt);
    }
    for (const auto& wp : waypoints) {
        expandRect(bounds, hasPoint, wp);
    }
    path.bounds = hasPoint ? bounds : Rect{};
}

void buildBezierWirePath(
    Vec2 start,
    Vec2 end,
    Vec2 startDir,
    Vec2 endDir,
    std::span<const Vec2> waypoints,
    float linkStrength,
    WirePath& outPath) {
    const Vec2 sDir = normalizeOr(startDir, {1.0f, 0.0f});
    const Vec2 eDir = normalizeOr(endDir, {-1.0f, 0.0f});

    if (waypoints.empty()) {
        const float sStart = easeLinkStrength(start, end, linkStrength);
        const float sEnd = easeLinkStrength(start, end, linkStrength);
        CubicBezierSegment seg;
        seg.p0 = start;
        seg.p1 = start + sDir * sStart;
        seg.p2 = end + eDir * sEnd;
        seg.p3 = end;
        seg.waypointSpan = 0;
        outPath.bezierSegments.push_back(seg);
    } else {
        std::vector<Vec2> knots;
        knots.reserve(waypoints.size() + 2);
        knots.push_back(start);
        for (const auto& wp : waypoints) {
            knots.push_back(wp);
        }
        knots.push_back(end);

        const size_t n = knots.size();
        std::vector<Vec2> tangents(n);
        tangents[0] = sDir;
        tangents[n - 1] = Vec2{-eDir.x, -eDir.y}; // arriving direction into end pin

        for (size_t k = 1; k + 1 < n; ++k) {
            const Vec2 vPrev = knots[k] - knots[k - 1];
            const Vec2 vNext = knots[k + 1] - knots[k];
            const float dPrev = length(vPrev);
            const float dNext = length(vNext);
            if (dPrev <= kEps && dNext <= kEps) {
                tangents[k] = sDir;
            } else if (dPrev <= kEps) {
                tangents[k] = {vNext.x / dNext, vNext.y / dNext};
            } else if (dNext <= kEps) {
                tangents[k] = {vPrev.x / dPrev, vPrev.y / dPrev};
            } else {
                const Vec2 uPrev{vPrev.x / dPrev, vPrev.y / dPrev};
                const Vec2 uNext{vNext.x / dNext, vNext.y / dNext};
                const Vec2 sum = uPrev + uNext;
                if (lengthSq(sum) > 1e-4f) {
                    tangents[k] = normalizeOr(sum, uPrev);
                } else {
                    // 180-degree hairpin fallback: smooth perpendicular tangent
                    tangents[k] = {-uPrev.y, uPrev.x};
                }
            }
        }

        outPath.bezierSegments.reserve(n - 1);
        // Limit perpendicular Bezier overshoot at sharp waypoint corners (e.g. long feedback loops)
        // while keeping G1 tangent direction continuity and smooth gentle curves untouched.
        constexpr float kMaxCornerPerpOvershoot = 34.0f;
        for (size_t k = 0; k + 1 < n; ++k) {
            const Vec2 q0 = knots[k];
            const Vec2 q1 = knots[k + 1];
            const Vec2 chord = q1 - q0;
            const float dist = length(chord);
            const Vec2 chordDir = (dist > kEps) ? Vec2{chord.x / dist, chord.y / dist} : Vec2{1.0f, 0.0f};

            float hOut = dist / 3.0f;
            float hIn = dist / 3.0f;

            if (k == 0) {
                if (dot(chord, tangents[0]) < 0.0f) {
                    hOut = easeLinkStrength(q0, q1, linkStrength * 0.75f);
                } else {
                    hOut = std::min(easeLinkStrength(q0, q1, linkStrength), dist * 0.42f);
                }
            } else {
                const float perpOut = std::abs(tangents[k].x * chordDir.y - tangents[k].y * chordDir.x);
                if (perpOut > 0.15f) {
                    hOut = std::min(hOut, kMaxCornerPerpOvershoot / perpOut);
                }
            }

            if (k + 1 == n - 1) {
                if (dot(chord, tangents[n - 1]) < 0.0f) {
                    hIn = easeLinkStrength(q0, q1, linkStrength * 0.75f);
                } else {
                    hIn = std::min(easeLinkStrength(q0, q1, linkStrength), dist * 0.42f);
                }
            } else {
                const float perpIn = std::abs(tangents[k + 1].x * chordDir.y - tangents[k + 1].y * chordDir.x);
                if (perpIn > 0.15f) {
                    hIn = std::min(hIn, kMaxCornerPerpOvershoot / perpIn);
                }
            }

            CubicBezierSegment seg;
            seg.p0 = q0;
            seg.p1 = q0 + tangents[k] * hOut;
            seg.p2 = q1 - tangents[k + 1] * hIn;
            seg.p3 = q1;
            seg.waypointSpan = k;
            outPath.bezierSegments.push_back(seg);
        }
    }

    // Sample all cubic segments into a uniform polyline for hit-testing, flow, and anchor sampling
    for (size_t segIdx = 0; segIdx < outPath.bezierSegments.size(); ++segIdx) {
        const auto& seg = outPath.bezierSegments[segIdx];
        const float approxLen =
            length(seg.p1 - seg.p0) + length(seg.p2 - seg.p1) + length(seg.p3 - seg.p2);
        const int subdivs = std::clamp(static_cast<int>(std::ceil(approxLen / 10.0f)), 12, 48);

        if (segIdx == 0) {
            outPath.polyline.push_back(seg.p0);
        }
        for (int s = 1; s <= subdivs; ++s) {
            const float t = static_cast<float>(s) / static_cast<float>(subdivs);
            const Vec2 pt = (s == subdivs) ? seg.p3 : evalCubic(seg.p0, seg.p1, seg.p2, seg.p3, t);
            outPath.polyline.push_back(pt);
            outPath.edgeWaypointSpan.push_back(seg.waypointSpan);
        }
    }
}

void buildStraightWirePath(
    Vec2 start,
    Vec2 end,
    Vec2 startDir,
    Vec2 endDir,
    std::span<const Vec2> waypoints,
    WirePath& outPath) {
    const Vec2 sDir = normalizeOr(startDir, {1.0f, 0.0f});
    const Vec2 eDir = normalizeOr(endDir, {-1.0f, 0.0f});

    auto computePinStub = [&](Vec2 pinPos, Vec2 pinDir, Vec2 targetPos, bool directNoWaypoints) -> float {
        const Vec2 toTarget = targetPos - pinPos;
        const float dist = length(toTarget);
        if (dist <= kEps) {
            return 0.0f;
        }
        const float cosForward = dot(toTarget, pinDir) / dist;
        // Fade stub smoothly to 0 as the wire turns perpendicular or backwards,
        // preventing 180-degree hairpin spikes and ImGui polyline miter collapse.
        const float angleScale = std::clamp((cosForward - 0.15f) / 0.35f, 0.0f, 1.0f);
        if (angleScale <= 0.0f) {
            return 0.0f;
        }
        float stub = kStraightPinStub;
        if (directNoWaypoints) {
            const float proj = dot(toTarget, pinDir);
            if (proj < 2.0f * kStraightPinStub) {
                stub = std::max(0.0f, proj * 0.4f);
            }
        } else if (dist < kStraightPinStub) {
            stub = dist * 0.4f;
        }
        return stub * angleScale;
    };

    const Vec2 firstTarget = waypoints.empty() ? end : waypoints.front();
    const Vec2 lastTarget = waypoints.empty() ? start : waypoints.back();
    const float stubStart = computePinStub(start, sDir, firstTarget, waypoints.empty());
    const float stubEnd = computePinStub(end, eDir, lastTarget, waypoints.empty());

    const Vec2 startStub = start + sDir * stubStart;
    const Vec2 endStub = end + eDir * stubEnd;

    std::vector<RawVertex> raw;
    raw.reserve(waypoints.size() + 4);
    raw.push_back(RawVertex{start, 0, true, false});
    if (stubStart > 0.5f) {
        raw.push_back(RawVertex{startStub, 0, false, false});
    } else {
        raw.back().outgoingIsStub = false;
    }

    for (size_t i = 0; i < waypoints.size(); ++i) {
        raw.push_back(RawVertex{waypoints[i], i + 1, false, true});
    }

    const size_t lastSpan = waypoints.size();
    if (stubEnd > 0.5f) {
        raw.push_back(RawVertex{endStub, lastSpan, true, false});
    }
    raw.push_back(RawVertex{end, lastSpan, true, false});

    buildRoundedPolyline(raw, kStraightCornerRadius, /*arcSubdivisions=*/4, outPath);
}

void buildRightAngleWirePath(
    Vec2 start,
    Vec2 end,
    Vec2 startDir,
    Vec2 endDir,
    std::span<const Vec2> waypoints,
    WirePath& outPath) {
    const float sDirX = (startDir.x < -0.01f) ? -1.0f : 1.0f;
    const float eDirX = (endDir.x > 0.01f) ? 1.0f : -1.0f;
    const float arriveDirX = -eDirX;

    std::vector<RawVertex> raw;

    if (waypoints.empty()) {
        const float forwardDx = (end.x - start.x) * sDirX;
        if (forwardDx >= 0.0f) {
            if (std::abs(end.y - start.y) < 0.5f) {
                raw.push_back(RawVertex{start, 0, false, false});
                raw.push_back(RawVertex{end, 0, false, false});
            } else {
                const float midX = (start.x + end.x) * 0.5f;
                const bool stubTooShort = (forwardDx < 2.0f * kRightAnglePinStub);
                raw.push_back(RawVertex{start, 0, stubTooShort, false});
                raw.push_back(RawVertex{{midX, start.y}, 0, false, false});
                raw.push_back(RawVertex{{midX, end.y}, 0, stubTooShort, false});
                raw.push_back(RawVertex{end, 0, stubTooShort, false});
            }
        } else {
            // Backward / loopback wire: exit via stubs and route around midY
            const Vec2 s1{start.x + sDirX * kRightAnglePinStub, start.y};
            const Vec2 e1{end.x + eDirX * kRightAnglePinStub, end.y};
            const float midY = (std::abs(start.y - end.y) < 32.0f)
                ? (std::min(start.y, end.y) - 48.0f)
                : ((start.y + end.y) * 0.5f);
            raw.push_back(RawVertex{start, 0, true, false});
            raw.push_back(RawVertex{s1, 0, false, false});
            raw.push_back(RawVertex{{s1.x, midY}, 0, false, false});
            raw.push_back(RawVertex{{e1.x, midY}, 0, false, false});
            raw.push_back(RawVertex{e1, 0, true, false});
            raw.push_back(RawVertex{end, 0, true, false});
        }

        buildRoundedPolyline(raw, kRightAngleCornerRadius, /*arcSubdivisions=*/5, outPath);
        return;
    }

    // With waypoints: exit horizontally to s1, route orthogonally through every waypoint to e1, then enter end.
    float stubStart = kRightAnglePinStub;
    {
        const float forwardToFirst = (waypoints.front().x - start.x) * sDirX;
        if (std::abs(waypoints.front().y - start.y) < 1.0f &&
            forwardToFirst > 0.0f && forwardToFirst < kRightAnglePinStub) {
            stubStart = forwardToFirst;
        }
    }
    float stubEnd = kRightAnglePinStub;
    {
        const float backwardFromEnd = (waypoints.back().x - end.x) * eDirX;
        if (std::abs(waypoints.back().y - end.y) < 1.0f &&
            backwardFromEnd > 0.0f && backwardFromEnd < kRightAnglePinStub) {
            stubEnd = backwardFromEnd;
        }
    }

    const Vec2 s1{start.x + sDirX * stubStart, start.y};
    const Vec2 e1{end.x + eDirX * stubEnd, end.y};

    raw.reserve(waypoints.size() * 3 + 6);
    raw.push_back(RawVertex{start, 0, true, false});
    raw.push_back(RawVertex{s1, 0, false, false});

    Vec2 cur = s1;
    bool arrivedHoriz = true;
    float prevSignX = sDirX;
    float prevSignY = 0.0f;

    auto pushPoint = [&](Vec2 pt, size_t outgoingSpan, bool isStub, bool split) {
        const float dx = pt.x - cur.x;
        const float dy = pt.y - cur.y;
        if (std::abs(dx) > 0.5f || std::abs(dy) > 0.5f) {
            if (std::abs(dx) >= std::abs(dy)) {
                arrivedHoriz = true;
                prevSignX = (dx >= 0.0f) ? 1.0f : -1.0f;
            } else {
                arrivedHoriz = false;
                prevSignY = (dy >= 0.0f) ? 1.0f : -1.0f;
            }
        }
        raw.push_back(RawVertex{pt, outgoingSpan, isStub, split});
        cur = pt;
    };

    auto routeL = [&](Vec2 target, bool horizFirst, size_t span, size_t nextSpan, bool targetIsWaypoint) {
        const float dx = target.x - cur.x;
        const float dy = target.y - cur.y;
        if (std::abs(dx) >= 0.5f && std::abs(dy) >= 0.5f) {
            const Vec2 corner = horizFirst ? Vec2{target.x, cur.y} : Vec2{cur.x, target.y};
            pushPoint(corner, span, false, false);
        }
        pushPoint(target, nextSpan, false, targetIsWaypoint);
    };

    // 1. Span 0: s1 -> waypoints[0]
    {
        const Vec2 w0 = waypoints[0];
        const float dx0 = (w0.x - s1.x) * sDirX;
        const float dy0 = w0.y - s1.y;
        if (dx0 < -0.5f && std::abs(dy0) < 0.5f) {
            // Directly behind s1 on the exact same horizontal line: detour vertically so we don't overlap stub
            const float detourY = s1.y - 32.0f;
            pushPoint({s1.x, detourY}, 0, false, false);
            pushPoint({w0.x, detourY}, 0, false, false);
            pushPoint(w0, 1, false, true);
        } else {
            bool horizFirst = false;
            if (dx0 < -0.5f) {
                horizFirst = false;
            } else if (waypoints.size() >= 2) {
                const Vec2 w1 = waypoints[1];
                horizFirst = (std::abs(w1.x - w0.x) >= std::abs(w1.y - w0.y));
            } else {
                const float minY = std::min(start.y, end.y);
                const float maxY = std::max(start.y, end.y);
                const bool betweenY = (w0.y > minY + 0.5f) && (w0.y < maxY - 0.5f);
                horizFirst = betweenY;
            }
            routeL(w0, horizFirst, 0, 1, true);
        }
    }

    // 2. Intermediate spans: waypoints[i-1] -> waypoints[i]
    for (size_t i = 1; i < waypoints.size(); ++i) {
        const Vec2 target = waypoints[i];
        const float dx = target.x - cur.x;
        const float dy = target.y - cur.y;
        bool horizFirst = true;
        if (arrivedHoriz) {
            horizFirst = (dx * prevSignX >= -0.5f);
        } else {
            horizFirst = (dy * prevSignY < -0.5f);
        }
        routeL(target, horizFirst, i, i + 1, true);
    }

    // 3. Final span: waypoints.back() -> e1 -> end
    {
        const size_t lastSpan = waypoints.size();
        const float dx = e1.x - cur.x;
        const float dy = e1.y - cur.y;
        const bool aheadOfEndEntry = (dx * arriveDirX >= -0.5f);

        if (std::abs(dy) < 0.5f && aheadOfEndEntry) {
            pushPoint(e1, lastSpan, true, false);
        } else if (std::abs(dy) < 0.5f && !aheadOfEndEntry) {
            const float detourY = cur.y - 32.0f;
            pushPoint({cur.x, detourY}, lastSpan, false, false);
            pushPoint({e1.x, detourY}, lastSpan, false, false);
            pushPoint(e1, lastSpan, true, false);
        } else if (!aheadOfEndEntry) {
            // Last waypoint is past e1 on the pin side: must arrive at e1 vertically
            if (arrivedHoriz && (dx * prevSignX < -0.5f)) {
                const float midY = (cur.y + e1.y) * 0.5f;
                pushPoint({cur.x, midY}, lastSpan, false, false);
                pushPoint({e1.x, midY}, lastSpan, false, false);
                pushPoint(e1, lastSpan, true, false);
            } else {
                pushPoint({e1.x, cur.y}, lastSpan, false, false);
                pushPoint(e1, lastSpan, true, false);
            }
        } else {
            // Ahead of e1 on the entry side
            bool horizFirst = false;
            if (waypoints.size() == 1 && arrivedHoriz && (dx * prevSignX >= -0.5f)) {
                // Single detour waypoint: keep horizontal rail running cleanly through W0
                horizFirst = true;
            } else if (!arrivedHoriz && (dy * prevSignY < -0.5f)) {
                // Avoid 180-degree vertical reversal
                horizFirst = true;
            } else {
                horizFirst = false;
            }
            if (std::abs(dx) >= 0.5f && std::abs(dy) >= 0.5f) {
                const Vec2 corner = horizFirst ? Vec2{e1.x, cur.y} : Vec2{cur.x, e1.y};
                pushPoint(corner, lastSpan, false, false);
            }
            pushPoint(e1, lastSpan, true, false);
        }

        pushPoint(end, lastSpan, true, false);
    }

    buildRoundedPolyline(raw, kRightAngleCornerRadius, /*arcSubdivisions=*/5, outPath);
}

float minDistanceToWaypoints(Vec2 p, std::span<const Vec2> waypoints) {
    float best = std::numeric_limits<float>::max();
    for (const auto& wp : waypoints) {
        best = std::min(best, length(p - wp));
    }
    return best;
}

} // namespace

WirePath computeWirePath(
    Vec2 start,
    Vec2 end,
    Vec2 startDir,
    Vec2 endDir,
    std::span<const Vec2> waypoints,
    LinkStyle style,
    float linkStrength) {
    WirePath path;
    path.style = style;

    switch (style) {
        case LinkStyle::Straight:
            buildStraightWirePath(start, end, startDir, endDir, waypoints, path);
            break;
        case LinkStyle::RightAngle:
            buildRightAngleWirePath(start, end, startDir, endDir, waypoints, path);
            break;
        case LinkStyle::Bezier:
        default:
            buildBezierWirePath(start, end, startDir, endDir, waypoints, linkStrength, path);
            break;
    }

    finalizeWirePath(path, waypoints);
    return path;
}

Vec2 sampleWirePathPoint(
    const WirePath& path,
    float dist,
    Vec2* outTangent,
    size_t* outWaypointSpan) {
    if (path.polyline.empty()) {
        if (outTangent) *outTangent = {1.0f, 0.0f};
        if (outWaypointSpan) *outWaypointSpan = 0;
        return {};
    }
    if (path.polyline.size() == 1 || path.totalLength <= kEps) {
        if (outTangent) *outTangent = {1.0f, 0.0f};
        if (outWaypointSpan) {
            *outWaypointSpan = path.edgeWaypointSpan.empty() ? 0 : path.edgeWaypointSpan.front();
        }
        return path.polyline.front();
    }

    const float clamped = std::clamp(dist, 0.0f, path.totalLength);
    auto it = std::lower_bound(path.cumulativeLengths.begin(), path.cumulativeLengths.end(), clamped);
    size_t idx = static_cast<size_t>(std::distance(path.cumulativeLengths.begin(), it));
    if (idx == 0) {
        idx = 1;
    } else if (idx >= path.polyline.size()) {
        idx = path.polyline.size() - 1;
    }

    const float d0 = path.cumulativeLengths[idx - 1];
    const float d1 = path.cumulativeLengths[idx];
    const Vec2 p0 = path.polyline[idx - 1];
    const Vec2 p1 = path.polyline[idx];
    const float segLen = d1 - d0;
    const float localT = (segLen > kEps) ? std::clamp((clamped - d0) / segLen, 0.0f, 1.0f) : 0.0f;

    if (outTangent) {
        *outTangent = normalizeOr(p1 - p0, {1.0f, 0.0f});
    }
    if (outWaypointSpan) {
        const size_t edgeIdx = idx - 1;
        *outWaypointSpan = (edgeIdx < path.edgeWaypointSpan.size()) ? path.edgeWaypointSpan[edgeIdx] : 0;
    }
    return lerp(p0, p1, localT);
}

WirePointHitResult hitTestWirePathPoint(const WirePath& path, Vec2 point, float maxDistance) {
    WirePointHitResult res;
    if (path.polyline.size() < 2) {
        res.distance = std::numeric_limits<float>::max();
        return res;
    }

    if (std::isfinite(maxDistance) && maxDistance >= 0.0f) {
        if (point.x < path.bounds.min.x - maxDistance || point.x > path.bounds.max.x + maxDistance ||
            point.y < path.bounds.min.y - maxDistance || point.y > path.bounds.max.y + maxDistance) {
            res.distance = std::numeric_limits<float>::max();
            return res;
        }
    }

    float bestDistSq = std::numeric_limits<float>::max();
    Vec2 bestPoint = path.polyline.front();
    size_t bestSpan = 0;
    float bestArcDist = 0.0f;

    for (size_t i = 0; i + 1 < path.polyline.size(); ++i) {
        const Vec2 a = path.polyline[i];
        const Vec2 b = path.polyline[i + 1];
        const Vec2 ab = b - a;
        const float abLenSq = lengthSq(ab);
        float t = 0.0f;
        if (abLenSq > kEps * kEps) {
            t = std::clamp(dot(point - a, ab) / abLenSq, 0.0f, 1.0f);
        }
        const Vec2 proj = lerp(a, b, t);
        const float dSq = lengthSq(point - proj);
        if (dSq < bestDistSq) {
            bestDistSq = dSq;
            bestPoint = proj;
            bestSpan = (i < path.edgeWaypointSpan.size()) ? path.edgeWaypointSpan[i] : 0;
            const float d0 = (i < path.cumulativeLengths.size()) ? path.cumulativeLengths[i] : 0.0f;
            const float d1 = (i + 1 < path.cumulativeLengths.size()) ? path.cumulativeLengths[i + 1] : d0;
            bestArcDist = d0 + (d1 - d0) * t;
        }
    }

    res.distance = std::sqrt(bestDistSq);
    res.closestPoint = bestPoint;
    res.waypointSpan = bestSpan;
    res.arcDistance = bestArcDist;
    res.hit = (res.distance <= maxDistance);
    return res;
}

bool segmentIntersectsRect(Vec2 a, Vec2 b, const Rect& rect) {
    const float dx = b.x - a.x;
    const float dy = b.y - a.y;

    float tMin = 0.0f;
    float tMax = 1.0f;

    if (std::abs(dx) < 1e-7f) {
        if (a.x < rect.min.x || a.x > rect.max.x) return false;
    } else {
        const float invDx = 1.0f / dx;
        float t1 = (rect.min.x - a.x) * invDx;
        float t2 = (rect.max.x - a.x) * invDx;
        if (t1 > t2) std::swap(t1, t2);
        tMin = std::max(tMin, t1);
        tMax = std::min(tMax, t2);
        if (tMin > tMax) return false;
    }

    if (std::abs(dy) < 1e-7f) {
        if (a.y < rect.min.y || a.y > rect.max.y) return false;
    } else {
        const float invDy = 1.0f / dy;
        float t1 = (rect.min.y - a.y) * invDy;
        float t2 = (rect.max.y - a.y) * invDy;
        if (t1 > t2) std::swap(t1, t2);
        tMin = std::max(tMin, t1);
        tMax = std::min(tMax, t2);
        if (tMin > tMax) return false;
    }

    return true;
}

bool hitTestWirePathRect(const WirePath& path, const Rect& rect, bool allowIntersect) {
    if (path.polyline.size() < 2) {
        return false;
    }

    const bool boundsContained =
        path.bounds.min.x >= rect.min.x && path.bounds.max.x <= rect.max.x &&
        path.bounds.min.y >= rect.min.y && path.bounds.max.y <= rect.max.y;
    if (boundsContained) {
        return true;
    }

    if (!allowIntersect) {
        return false;
    }

    const bool boundsOverlap =
        path.bounds.min.x <= rect.max.x && path.bounds.max.x >= rect.min.x &&
        path.bounds.min.y <= rect.max.y && path.bounds.max.y >= rect.min.y;
    if (!boundsOverlap) {
        return false;
    }

    for (size_t i = 0; i + 1 < path.polyline.size(); ++i) {
        if (segmentIntersectsRect(path.polyline[i], path.polyline[i + 1], rect)) {
            return true;
        }
    }
    return false;
}

FlowLabelAnchor computeFlowLabelAnchor(
    const WirePath& path,
    std::span<const Vec2> waypoints,
    size_t staggerIndex,
    float zoom,
    float minZoom,
    float minScreenLengthPx,
    std::optional<size_t> labelWaypointIndex,
    Vec2 labelHalfSize,
    const Rect* startNodeBounds,
    const Rect* endNodeBounds) {
    FlowLabelAnchor anchor;
    anchor.totalLength = path.totalLength;

    if (path.polyline.empty() || !std::isfinite(path.totalLength) || path.totalLength <= kEps) {
        anchor.visible = false;
        return anchor;
    }

    const float effectiveZoom = (std::isfinite(zoom) && zoom > 0.0f) ? zoom : 0.0f;
    const float screenLen = path.totalLength * effectiveZoom;
    anchor.visible = (effectiveZoom >= minZoom) && (screenLen >= minScreenLengthPx);

    // When the flow label is explicitly pinned to a waypoint, sit directly on it
    // and act as that waypoint's interactive handle.
    if (labelWaypointIndex.has_value() && *labelWaypointIndex < waypoints.size()) {
        const size_t wpIdx = *labelWaypointIndex;
        const Vec2 wpPos = waypoints[wpIdx];
        const auto hit = hitTestWirePathPoint(path, wpPos, std::numeric_limits<float>::max());
        Vec2 tangent{1.0f, 0.0f};
        (void)sampleWirePathPoint(path, hit.arcDistance, &tangent);
        anchor.position = wpPos;
        anchor.tangent = tangent;
        const float rawT = (path.totalLength > kEps && std::isfinite(hit.arcDistance))
            ? (hit.arcDistance / path.totalLength)
            : 0.5f;
        anchor.t = std::isfinite(rawT) ? std::clamp(rawT, 0.0f, 1.0f) : 0.5f;
        anchor.waypointSpan = wpIdx;
        anchor.anchoredOnWaypoint = true;
        return anchor;
    }

    const float halfW = std::isfinite(labelHalfSize.x) ? std::max(0.0f, labelHalfSize.x) : 24.0f;
    const float halfH = std::isfinite(labelHalfSize.y) ? std::max(0.0f, labelHalfSize.y) : 8.0f;
    constexpr float kNodeClearancePad = 4.0f;

    auto overlapsEndpointNodes = [&](Vec2 pos) -> bool {
        const Rect pill{
            pos.x - halfW - kNodeClearancePad,
            pos.y - halfH - kNodeClearancePad,
            pos.x + halfW + kNodeClearancePad,
            pos.y + halfH + kNodeClearancePad
        };
        if (startNodeBounds && rectsOverlap(pill, *startNodeBounds)) return true;
        if (endNodeBounds && rectsOverlap(pill, *endNodeBounds)) return true;
        return false;
    };

    auto isCandidateClear = [&](Vec2 pos) -> bool {
        if (overlapsEndpointNodes(pos)) return false;
        if (!waypoints.empty() && minDistanceToWaypoints(pos, waypoints) < kWaypointLabelClearance) {
            return false;
        }
        return true;
    };

    // Place floating flow labels close to the source (output) or target (input) node
    // so they stay readable near their owning pin and clear of mid-channel wire crossings.
    const bool nearTarget = (staggerIndex & kLabelTargetSideFlag) != 0;
    const size_t slot = (staggerIndex & ~kLabelTargetSideFlag) % 5;
    const float minPinOffset = std::max(kLabelPinBaseOffsetPx, halfW + 14.0f);
    const float maxPinOffset = path.totalLength * 0.46f;
    float targetDist = 0.5f * path.totalLength;

    if (maxPinOffset >= minPinOffset) {
        const float desiredOffset = std::max(minPinOffset, kLabelPinOffsets[slot] + std::max(0.0f, halfW - 24.0f));
        const float clampedOffset = std::clamp(desiredOffset, minPinOffset, maxPinOffset);
        targetDist = nearTarget ? (path.totalLength - clampedOffset) : clampedOffset;
    } else if (slot > 0) {
        // Short wire with multiple colliding labels: fall back to fractional stagger
        targetDist = kStaggerFractions[slot] * path.totalLength;
    }

    Vec2 tangent{1.0f, 0.0f};
    size_t edgeSpan = 0;
    Vec2 pos = sampleWirePathPoint(path, targetDist, &tangent, &edgeSpan);

    // Slide inward along the wire (never backward into an endpoint node!) until clear of
    // both endpoint node cards and any circular waypoint handles.
    if (!isCandidateClear(pos)) {
        const float dirSign = nearTarget ? -1.0f : 1.0f;
        const float minClamp = std::min(minPinOffset, path.totalLength * 0.45f);
        const float maxClamp = std::max(path.totalLength - minPinOffset, path.totalLength * 0.55f);

        float bestDist = targetDist;
        bool foundClear = false;
        bool bestAvoidsNodes = !overlapsEndpointNodes(pos);
        float bestWpClearance = waypoints.empty() ? 1e6f : minDistanceToWaypoints(pos, waypoints);

        auto tryDist = [&](float candDist) {
            const float safeDist = std::isfinite(candDist) ? candDist : (0.5f * path.totalLength);
            const float clamped = std::clamp(safeDist, 0.0f, path.totalLength);
            const Vec2 candPos = sampleWirePathPoint(path, clamped, nullptr);
            const bool avoidsNodes = !overlapsEndpointNodes(candPos);
            const float wpClear = waypoints.empty() ? 1e6f : minDistanceToWaypoints(candPos, waypoints);
            if (avoidsNodes && wpClear >= kWaypointLabelClearance) {
                bestDist = clamped;
                foundClear = true;
                return true;
            }
            if ((avoidsNodes && !bestAvoidsNodes) ||
                (avoidsNodes == bestAvoidsNodes && wpClear > bestWpClearance)) {
                bestAvoidsNodes = avoidsNodes;
                bestWpClearance = wpClear;
                bestDist = clamped;
            }
            return false;
        };

        // March inward from targetDist toward the middle (and beyond if needed for steep exit loops)
        for (float step = 16.0f; step <= path.totalLength * 0.75f && !foundClear; step += 16.0f) {
            const float cand = targetDist + step * dirSign;
            if (cand < minClamp - 1.0f || cand > maxClamp + 1.0f) break;
            if (tryDist(cand)) break;
        }
        // Fallback: check exact midpoint if still obstructed
        if (!foundClear) {
            tryDist(0.5f * path.totalLength);
        }

        targetDist = bestDist;
        pos = sampleWirePathPoint(path, bestDist, &tangent, &edgeSpan);
    }

    anchor.t = (path.totalLength > kEps) ? std::clamp(targetDist / path.totalLength, 0.0f, 1.0f) : 0.5f;
    anchor.position = pos;
    anchor.tangent = tangent;
    anchor.waypointSpan = std::min(edgeSpan, waypoints.size());
    anchor.anchoredOnWaypoint = false;
    return anchor;
}

std::vector<size_t> computeLinkStaggerIndices(std::span<const LinkTopologyEntry> links) {
    const size_t count = links.size();
    std::vector<size_t> result(count, 0);
    if (count == 0) {
        return result;
    }

    // Group 1: Fan-out splitters (same output port with >= 2 outgoing wires)
    std::unordered_map<uint64_t, std::vector<size_t>> fanoutGroups;
    fanoutGroups.reserve(count);

    // Group 2: Fan-in mergers (same input port with >= 2 incoming wires)
    std::unordered_map<uint64_t, std::vector<size_t>> faninGroups;
    faninGroups.reserve(count);

    // Group 3: Parallel wires between the same unordered node pair
    std::map<std::pair<uint64_t, uint64_t>, std::vector<size_t>> parallelGroups;

    for (size_t i = 0; i < count; ++i) {
        const auto& e = links[i];
        fanoutGroups[e.fromPortId].push_back(i);
        faninGroups[e.toPortId].push_back(i);
        const uint64_t lo = std::min(e.fromNodeId, e.toNodeId);
        const uint64_t hi = std::max(e.fromNodeId, e.toNodeId);
        parallelGroups[{lo, hi}].push_back(i);
    }

    std::vector<size_t> fanoutGroupSize(count, 1);
    std::vector<size_t> fanoutRank(count, 0);
    for (auto& [portId, indices] : fanoutGroups) {
        if (indices.size() < 2) continue;
        std::sort(indices.begin(), indices.end(), [&](size_t a, size_t b) {
            const auto& la = links[a];
            const auto& lb = links[b];
            if (la.toNodeY != lb.toNodeY) return la.toNodeY < lb.toNodeY;
            if (la.toPortOrder != lb.toPortOrder) return la.toPortOrder < lb.toPortOrder;
            if (la.toPortId != lb.toPortId) return la.toPortId < lb.toPortId;
            return la.connectionId < lb.connectionId;
        });
        for (size_t r = 0; r < indices.size(); ++r) {
            fanoutGroupSize[indices[r]] = indices.size();
            fanoutRank[indices[r]] = r;
        }
    }

    std::vector<size_t> faninGroupSize(count, 1);
    std::vector<size_t> faninRank(count, 0);
    for (auto& [portId, indices] : faninGroups) {
        if (indices.size() < 2) continue;
        std::sort(indices.begin(), indices.end(), [&](size_t a, size_t b) {
            const auto& la = links[a];
            const auto& lb = links[b];
            if (la.fromNodeY != lb.fromNodeY) return la.fromNodeY < lb.fromNodeY;
            if (la.fromPortOrder != lb.fromPortOrder) return la.fromPortOrder < lb.fromPortOrder;
            if (la.fromPortId != lb.fromPortId) return la.fromPortId < lb.fromPortId;
            return la.connectionId < lb.connectionId;
        });
        for (size_t r = 0; r < indices.size(); ++r) {
            faninGroupSize[indices[r]] = indices.size();
            faninRank[indices[r]] = r;
        }
    }

    std::vector<size_t> parallelGroupSize(count, 1);
    std::vector<size_t> parallelRank(count, 0);
    for (auto& [nodePair, indices] : parallelGroups) {
        if (indices.size() < 2) continue;
        std::sort(indices.begin(), indices.end(), [&](size_t a, size_t b) {
            const auto& la = links[a];
            const auto& lb = links[b];
            if (la.fromNodeId != lb.fromNodeId) return la.fromNodeId < lb.fromNodeId;
            if (la.fromPortOrder != lb.fromPortOrder) return la.fromPortOrder < lb.fromPortOrder;
            if (la.toPortOrder != lb.toPortOrder) return la.toPortOrder < lb.toPortOrder;
            if (la.fromPortId != lb.fromPortId) return la.fromPortId < lb.fromPortId;
            if (la.toPortId != lb.toPortId) return la.toPortId < lb.toPortId;
            return la.connectionId < lb.connectionId;
        });
        for (size_t r = 0; r < indices.size(); ++r) {
            parallelGroupSize[indices[r]] = indices.size();
            parallelRank[indices[r]] = r;
        }
    }

    // Smart pin-proximate placement:
    // - 1:N fan-out splitter feeding dedicated 1:1 input pins -> anchor near target pin (slot 0),
    //   giving every consumer its own clean label right beside its input socket.
    // - Parallel multi-wires between the same node pair -> alternate source-side & target-side
    //   slots (src 0, tgt 0, src 1, tgt 1, src 2) so labels never collide horizontally.
    // - N:M many-to-many -> stagger along source-side slots by fanoutRank.
    // - 1:1 or N:1 fan-in merger -> anchor near source pin (slot 0), keeping each producer's
    //   outgoing rate right beside its output socket.
    for (size_t i = 0; i < count; ++i) {
        const bool inFanout = fanoutGroupSize[i] >= 2;
        const bool inFanin = faninGroupSize[i] >= 2;
        const bool inParallel = parallelGroupSize[i] >= 2;

        if (inParallel) {
            const size_t r = parallelRank[i];
            const bool useTarget = (r % 2) == 1;
            const size_t slot = (r / 2) % 5;
            result[i] = useTarget ? (kLabelTargetSideFlag | slot) : slot;
        } else if (inFanout && !inFanin) {
            // Dedicated consumer input pin: sit right beside the target pin!
            result[i] = kLabelTargetSideFlag;
        } else if (inFanout && inFanin) {
            // Both source and target pins have multiple wires: stagger on source side by fanoutRank
            result[i] = fanoutRank[i] % 5;
        } else {
            // 1:1 wire or N:1 merger: sit right beside the source pin!
            result[i] = 0;
        }
    }

    return result;
}

FlowLodParams computeFlowLodParams(float zoom, float baseMarkerDistance) {
    FlowLodParams params;
    if (!std::isfinite(zoom) || zoom < kFlowLodWireMinZoom) {
        params.mode = FlowLodMode::Skip;
        params.effectiveMarkerDistance = (std::isfinite(baseMarkerDistance) && baseMarkerDistance > 0.0f)
            ? baseMarkerDistance : 30.0f;
        params.markerSegments = 0;
        return params;
    }

    const float base = (std::isfinite(baseMarkerDistance) && baseMarkerDistance > 0.0f)
        ? baseMarkerDistance : 30.0f;

    if (zoom < kFlowLodMarkerMinZoom) {
        params.mode = FlowLodMode::WireOnly;
        params.effectiveMarkerDistance = base;
        params.markerSegments = 0;
        return params;
    }

    params.effectiveMarkerDistance = std::max(base, kFlowMinScreenMarkerSpacing / zoom);
    if (zoom < kFlowLodHighPolyMinZoom) {
        params.mode = FlowLodMode::LowPolyMarkers;
        params.markerSegments = 6;
    } else {
        params.mode = FlowLodMode::FullMarkers;
        params.markerSegments = 12;
    }
    return params;
}

WireDrawLodParams computeWireDrawLodParams(float zoom) {
    WireDrawLodParams params;
    if (!std::isfinite(zoom) || zoom <= 0.0f || zoom >= kWireDrawLodThreshold) {
        return params;
    }
    params.simplified = true;
    params.bezierSegments = (zoom < kWireDrawUltraLowZoom) ? 3 : 5;
    params.polylineMinCanvasStep = 2.0f / std::max(zoom, 0.01f);
    return params;
}

Rect computeConnectionAABB(
    const Rect& fromBounds,
    const Rect& toBounds,
    std::span<const Vec2> waypoints,
    float padding) {
    Rect result{};
    bool hasPoint = false;
    expandRect(result, hasPoint, fromBounds.min);
    expandRect(result, hasPoint, fromBounds.max);
    expandRect(result, hasPoint, toBounds.min);
    expandRect(result, hasPoint, toBounds.max);
    for (const Vec2& wp : waypoints) {
        expandRect(result, hasPoint, wp);
    }
    if (!hasPoint) {
        return Rect{};
    }
    const float pad = (std::isfinite(padding) && padding > 0.0f) ? padding : 0.0f;
    result.min.x -= pad;
    result.min.y -= pad;
    result.max.x += pad;
    result.max.y += pad;
    return result;
}

Rect computeLinkPointsAABB(
    Vec2 start,
    Vec2 end,
    std::span<const Vec2> waypoints,
    float padding) {
    return computeConnectionAABB(Rect{start, start}, Rect{end, end}, waypoints, padding);
}

bool rectsOverlap(const Rect& a, const Rect& b) {
    if (!a.min.isFinite() || !a.max.isFinite() || !b.min.isFinite() || !b.max.isFinite()) {
        return false;
    }
    const float aMinX = std::min(a.min.x, a.max.x);
    const float aMaxX = std::max(a.min.x, a.max.x);
    const float aMinY = std::min(a.min.y, a.max.y);
    const float aMaxY = std::max(a.min.y, a.max.y);
    const float bMinX = std::min(b.min.x, b.max.x);
    const float bMaxX = std::max(b.min.x, b.max.x);
    const float bMinY = std::min(b.min.y, b.max.y);
    const float bMaxY = std::max(b.min.y, b.max.y);
    return aMaxX >= bMinX && aMinX <= bMaxX && aMaxY >= bMinY && aMinY <= bMaxY;
}

bool isConnectionVisibleInRect(
    const Rect& fromBounds,
    const Rect& toBounds,
    std::span<const Vec2> waypoints,
    const Rect& viewRect,
    float padding) {
    if (!fromBounds.min.isFinite() || !fromBounds.max.isFinite() ||
        !toBounds.min.isFinite() || !toBounds.max.isFinite()) {
        return false;
    }
    const Rect linkBounds = computeConnectionAABB(fromBounds, toBounds, waypoints, padding);
    return rectsOverlap(linkBounds, viewRect);
}

} // namespace wire_geom

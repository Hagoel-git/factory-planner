//------------------------------------------------------------------------------
// VERSION 0.9.1
//
// LICENSE
//   This software is dual-licensed to the public domain and under the following
//   license: you are granted a perpetual, irrevocable license to copy, modify,
//   publish, and distribute this file as you see fit.
//
// CREDITS
//   Written by Michal Cichon
//------------------------------------------------------------------------------
# include "imgui_node_editor_internal.h"
# include <cstdio> // snprintf
# include <cmath>
# include <string>
# include <bitset>
# include <climits>
# include <algorithm>
# include <sstream>
# include <type_traits>

// https://stackoverflow.com/a/8597498
# define DECLARE_HAS_NESTED(Name, Member)                                          \
                                                                                   \
    template<class T>                                                              \
    struct has_nested_ ## Name                                                     \
    {                                                                              \
        typedef char yes;                                                          \
        typedef yes(&no)[2];                                                       \
                                                                                   \
        template<class U> static yes test(decltype(U::Member)*);                   \
        template<class U> static no  test(...);                                    \
                                                                                   \
        static bool const value = sizeof(test<T>(0)) == sizeof(yes);               \
    };


namespace ax {
namespace NodeEditor {
namespace Detail {

# if !defined(IMGUI_VERSION_NUM) || (IMGUI_VERSION_NUM < 18822)
# define DECLARE_KEY_TESTER(Key)                                                                    \
    DECLARE_HAS_NESTED(Key, Key)                                                                    \
    struct KeyTester_ ## Key                                                                        \
    {                                                                                               \
        template <typename T>                                                                       \
        static int Get(typename std::enable_if<has_nested_ ## Key<ImGuiKey_>::value, T>::type*)     \
        {                                                                                           \
            return ImGui::GetKeyIndex(T::Key);                                                      \
        }                                                                                           \
                                                                                                    \
        template <typename T>                                                                       \
        static int Get(typename std::enable_if<!has_nested_ ## Key<ImGuiKey_>::value, T>::type*)    \
        {                                                                                           \
            return -1;                                                                              \
        }                                                                                           \
    }

DECLARE_KEY_TESTER(ImGuiKey_F);

static inline int GetKeyIndexForF()
{
    return KeyTester_ImGuiKey_F::Get<ImGuiKey_>(nullptr);
}
# else
static inline ImGuiKey GetKeyIndexForF()
{
    return ImGuiKey_F;
}
# endif

} // namespace Detail
} // namespace NodeEditor
} // namespace ax

// --- Fix for ImGui 1.92+ compatibility ---
static inline void ImRect_Floor(ImRect& r) 
{ 
    r.Min.x = IM_FLOOR(r.Min.x); 
    r.Min.y = IM_FLOOR(r.Min.y); 
    r.Max.x = IM_FLOOR(r.Max.x); 
    r.Max.y = IM_FLOOR(r.Max.y); 
}
// -----------------------------------------


//------------------------------------------------------------------------------
namespace ed = ax::NodeEditor::Detail;


//------------------------------------------------------------------------------
static const int c_BackgroundChannelCount = 1;
static const int c_LinkChannelCount       = 6;
static const int c_UserLayersCount        = 4;

static const int c_UserLayerChannelStart  = 0;
static const int c_BackgroundChannelStart = c_UserLayerChannelStart  + c_UserLayersCount;
static const int c_LinkStartChannel       = c_BackgroundChannelStart + c_BackgroundChannelCount;
static const int c_NodeStartChannel       = c_LinkStartChannel       + c_LinkChannelCount;

static const int c_BackgroundChannel_SelectionRect = c_BackgroundChannelStart + 0;

static const int c_UserChannel_Content         = c_UserLayerChannelStart + 1;
static const int c_UserChannel_Grid            = c_UserLayerChannelStart + 2;
static const int c_UserChannel_CanvasOverlay   = c_UserLayerChannelStart + 3;

static const int c_LinkChannel_Selection  = c_LinkStartChannel + 0;
static const int c_LinkChannel_Links      = c_LinkStartChannel + 1;
static const int c_LinkChannel_Flow       = c_LinkStartChannel + 2;
static const int c_LinkChannel_Labels     = c_LinkStartChannel + 3;
static const int c_LinkChannel_Waypoints  = c_LinkStartChannel + 4;
static const int c_LinkChannel_NewLink    = c_LinkStartChannel + 5;

static const int c_ChannelsPerNode           = 5;
static const int c_NodeBaseChannel           = 0;
static const int c_NodeBackgroundChannel     = 1;
static const int c_NodeUserBackgroundChannel = 2;
static const int c_NodePinChannel            = 3;
static const int c_NodeContentChannel        = 4;

static const float c_LinkSelectThickness        = 5.0f;  // canvas pixels
static const float c_WaypointHandleRadius       = 4.5f;  // canvas pixels
static const float c_WaypointHitRadius          = 8.0f;  // canvas pixels
static const float c_NavigationZoomMargin       = 0.1f;  // percentage of visible bounds
static const float c_MouseZoomDuration          = 0.15f; // seconds
static const float c_SelectionFadeOutDuration   = 0.15f; // seconds

static const auto  c_MaxMoveOverEdgeSpeed       = 10.0f;
static const auto  c_MaxMoveOverEdgeDistance    = 300.0f;

#if IMGUI_VERSION_NUM > 18101
static const auto  c_AllRoundCornersFlags = ImDrawFlags_RoundCornersAll;
#else
static const auto  c_AllRoundCornersFlags = 15;
#endif


//------------------------------------------------------------------------------
# if defined(_DEBUG) && defined(_WIN32)
extern "C" __declspec(dllimport) void __stdcall OutputDebugStringA(const char* string);

static void LogV(const char* fmt, va_list args)
{
    const int buffer_size = 1024;
    static char buffer[1024];

    vsnprintf(buffer, buffer_size - 1, fmt, args);
    buffer[buffer_size - 1] = 0;

    ImGui::LogText("\nNode Editor: %s", buffer);

    OutputDebugStringA("NodeEditor: ");
    OutputDebugStringA(buffer);
    OutputDebugStringA("\n");
}
# endif

void ed::Log(const char* fmt, ...)
{
# if defined(_DEBUG) && defined(_WIN32)
    va_list args;
    va_start(args, fmt);
    LogV(fmt, args);
    va_end(args);
# endif
}


//------------------------------------------------------------------------------
static void ImDrawListSplitter_Grow(ImDrawList* draw_list, ImDrawListSplitter* splitter, int channels_count)
{
    IM_ASSERT(splitter != nullptr);
    IM_ASSERT(splitter->_Count <= channels_count);

    if (splitter->_Count == 1)
    {
        splitter->Split(draw_list, channels_count);
        return;
    }

    int old_channels_count = splitter->_Channels.Size;
    if (old_channels_count < channels_count)
    {
        splitter->_Channels.reserve(channels_count);
        splitter->_Channels.resize(channels_count);
    }
    int old_used_channels_count = splitter->_Count;
    splitter->_Count = channels_count;

    for (int i = old_used_channels_count; i < channels_count; i++)
    {
        if (i >= old_channels_count)
        {
            IM_PLACEMENT_NEW(&splitter->_Channels[i]) ImDrawChannel();
        }
        else
        {
            splitter->_Channels[i]._CmdBuffer.resize(0);
            splitter->_Channels[i]._IdxBuffer.resize(0);
        }
    }
}

static void ImDrawList_ChannelsGrow(ImDrawList* draw_list, int channels_count)
{
    ImDrawListSplitter_Grow(draw_list, &draw_list->_Splitter, channels_count);
}

static void ImDrawListSplitter_SwapChannels(ImDrawListSplitter* splitter, int left, int right)
{
    IM_ASSERT(left < splitter->_Count && right < splitter->_Count);
    if (left == right)
        return;

    auto currentChannel = splitter->_Current;

    auto* leftCmdBuffer  = &splitter->_Channels[left]._CmdBuffer;
    auto* leftIdxBuffer  = &splitter->_Channels[left]._IdxBuffer;
    auto* rightCmdBuffer = &splitter->_Channels[right]._CmdBuffer;
    auto* rightIdxBuffer = &splitter->_Channels[right]._IdxBuffer;

    leftCmdBuffer->swap(*rightCmdBuffer);
    leftIdxBuffer->swap(*rightIdxBuffer);

    if (currentChannel == left)
        splitter->_Current = right;
    else if (currentChannel == right)
        splitter->_Current = left;
}

static void ImDrawList_SwapChannels(ImDrawList* drawList, int left, int right)
{
    ImDrawListSplitter_SwapChannels(&drawList->_Splitter, left, right);
}

static void ImDrawList_SwapSplitter(ImDrawList* drawList, ImDrawListSplitter& splitter)
{
    auto& currentSplitter = drawList->_Splitter;

    std::swap(currentSplitter._Current, splitter._Current);
    std::swap(currentSplitter._Count, splitter._Count);
    currentSplitter._Channels.swap(splitter._Channels);
}

//static void ImDrawList_TransformChannel_Inner(ImVector<ImDrawVert>& vtxBuffer, const ImVector<ImDrawIdx>& idxBuffer, const ImVector<ImDrawCmd>& cmdBuffer, const ImVec2& preOffset, const ImVec2& scale, const ImVec2& postOffset)
//{
//    auto idxRead = idxBuffer.Data;
//
//    int indexOffset = 0;
//    for (auto& cmd : cmdBuffer)
//    {
//        auto idxCount = cmd.ElemCount;
//
//        if (idxCount == 0) continue;
//
//        auto minIndex = idxRead[indexOffset];
//        auto maxIndex = idxRead[indexOffset];
//
//        for (auto i = 1u; i < idxCount; ++i)
//        {
//            auto idx = idxRead[indexOffset + i];
//            minIndex = std::min(minIndex, idx);
//            maxIndex = ImMax(maxIndex, idx);
//        }
//
//        for (auto vtx = vtxBuffer.Data + minIndex, vtxEnd = vtxBuffer.Data + maxIndex + 1; vtx < vtxEnd; ++vtx)
//        {
//            vtx->pos.x = (vtx->pos.x + preOffset.x) * scale.x + postOffset.x;
//            vtx->pos.y = (vtx->pos.y + preOffset.y) * scale.y + postOffset.y;
//        }
//
//        indexOffset += idxCount;
//    }
//}

//static void ImDrawList_TransformChannels(ImDrawList* drawList, int begin, int end, const ImVec2& preOffset, const ImVec2& scale, const ImVec2& postOffset)
//{
//    int lastCurrentChannel = drawList->_ChannelsCurrent;
//    if (lastCurrentChannel != 0)
//        drawList->ChannelsSetCurrent(0);
//
//    auto& vtxBuffer = drawList->VtxBuffer;
//
//    if (begin == 0 && begin != end)
//    {
//        ImDrawList_TransformChannel_Inner(vtxBuffer, drawList->IdxBuffer, drawList->CmdBuffer, preOffset, scale, postOffset);
//        ++begin;
//    }
//
//    for (int channelIndex = begin; channelIndex < end; ++channelIndex)
//    {
//        auto& channel = drawList->_Channels[channelIndex];
//        ImDrawList_TransformChannel_Inner(vtxBuffer, channel.IdxBuffer, channel.CmdBuffer, preOffset, scale, postOffset);
//    }
//
//    if (lastCurrentChannel != 0)
//        drawList->ChannelsSetCurrent(lastCurrentChannel);
//}

//static void ImDrawList_ClampClipRects_Inner(ImVector<ImDrawCmd>& cmdBuffer, const ImVec4& clipRect, const ImVec2& offset)
//{
//    for (auto& cmd : cmdBuffer)
//    {
//        cmd.ClipRect.x = ImMax(cmd.ClipRect.x + offset.x, clipRect.x);
//        cmd.ClipRect.y = ImMax(cmd.ClipRect.y + offset.y, clipRect.y);
//        cmd.ClipRect.z = std::min(cmd.ClipRect.z + offset.x, clipRect.z);
//        cmd.ClipRect.w = std::min(cmd.ClipRect.w + offset.y, clipRect.w);
//    }
//}

//static void ImDrawList_TranslateAndClampClipRects(ImDrawList* drawList, int begin, int end, const ImVec2& offset)
//{
//    int lastCurrentChannel = drawList->_ChannelsCurrent;
//    if (lastCurrentChannel != 0)
//        drawList->ChannelsSetCurrent(0);
//
//    auto clipRect = drawList->_ClipRectStack.back();
//
//    if (begin == 0 && begin != end)
//    {
//        ImDrawList_ClampClipRects_Inner(drawList->CmdBuffer, clipRect, offset);
//        ++begin;
//    }
//
//    for (int channelIndex = begin; channelIndex < end; ++channelIndex)
//    {
//        auto& channel = drawList->_Channels[channelIndex];
//        ImDrawList_ClampClipRects_Inner(channel.CmdBuffer, clipRect, offset);
//    }
//
//    if (lastCurrentChannel != 0)
//        drawList->ChannelsSetCurrent(lastCurrentChannel);
//}

//------------------------------------------------------------------------------
//
// Pin
//
//------------------------------------------------------------------------------
void ed::Pin::Draw(ImDrawList* drawList, DrawFlags flags)
{
    if (flags & Hovered)
    {
        drawList->ChannelsSetCurrent(m_Node->m_Channel + c_NodePinChannel);

        drawList->AddRectFilled(m_Bounds.Min, m_Bounds.Max,
            m_Color, m_Rounding, m_Corners);

        if (m_BorderWidth > 0.0f)
        {
            FringeScaleScope fringe(1.0f);
            drawList->AddRect(m_Bounds.Min, m_Bounds.Max,
                m_BorderColor, m_Rounding, m_Corners, m_BorderWidth);
        }

        if (!Editor->IsSelected(m_Node))
            m_Node->Draw(drawList, flags);
    }
}

ImVec2 ed::Pin::GetClosestPoint(const ImVec2& p) const
{
    auto pivot  = m_Pivot;
    auto extent = m_Radius + m_ArrowSize;

    if (m_SnapLinkToDir && extent > 0.0f)
    {
        pivot.Min += m_Dir * extent;
        pivot.Max += m_Dir * extent;

        extent = 0;
    }

    return ImRect_ClosestPoint(pivot, p, true, extent);
}

ImLine ed::Pin::GetClosestLine(const Pin* pin) const
{
    auto pivotA  =      m_Pivot;
    auto pivotB  = pin->m_Pivot;
    auto extentA =      m_Radius +      m_ArrowSize;
    auto extentB = pin->m_Radius + pin->m_ArrowSize;

    if (m_SnapLinkToDir && extentA > 0.0f)
    {
        pivotA.Min += m_Dir * extentA;
        pivotA.Max += m_Dir * extentA;

        extentA = 0;
    }

    if (pin->m_SnapLinkToDir && extentB > 0.0f)
    {
        pivotB.Min += pin->m_Dir * extentB;
        pivotB.Max += pin->m_Dir * extentB;

        extentB = 0;
    }

    return ImRect_ClosestLine(pivotA, pivotB, extentA, extentB);
}




//------------------------------------------------------------------------------
//
// Node
//
//------------------------------------------------------------------------------
bool ed::Node::AcceptDrag()
{
    m_DragStart = m_Bounds.Min;
    return true;
}

void ed::Node::UpdateDrag(const ImVec2& offset)
{
    auto size = m_Bounds.GetSize();
    m_Bounds.Min = ImFloor(m_DragStart + offset);
    m_Bounds.Max = m_Bounds.Min + size;
}

bool ed::Node::EndDrag()
{
    return m_Bounds.Min != m_DragStart;
}

void ed::Node::Draw(ImDrawList* drawList, DrawFlags flags)
{
    if (flags == Detail::Object::None)
    {
        drawList->ChannelsSetCurrent(m_Channel + c_NodeBackgroundChannel);

        drawList->AddRectFilled(
            m_Bounds.Min,
            m_Bounds.Max,
            m_Color, m_Rounding);

        DrawBorder(drawList, m_BorderColor, m_BorderWidth);
    }
    else if (flags & Selected)
    {
        const auto  borderColor = Editor->GetColor(StyleColor_SelNodeBorder);
        const auto& editorStyle = Editor->GetStyle();

        drawList->ChannelsSetCurrent(m_Channel + c_NodeBaseChannel);

        DrawBorder(drawList, borderColor, editorStyle.SelectedNodeBorderWidth, editorStyle.SelectedNodeBorderOffset);
    }
    else if (flags & Hovered)
    {
        const auto  borderColor = Editor->GetColor(StyleColor_HovNodeBorder);
        const auto& editorStyle = Editor->GetStyle();

        drawList->ChannelsSetCurrent(m_Channel + c_NodeBaseChannel);

        DrawBorder(drawList, borderColor, editorStyle.HoveredNodeBorderWidth, editorStyle.HoverNodeBorderOffset);
    }
}

void ed::Node::DrawBorder(ImDrawList* drawList, ImU32 color, float thickness, float offset)
{
    if (thickness > 0.0f)
    {
        const ImVec2 extraOffset = ImVec2(offset, offset);

        drawList->AddRect(m_Bounds.Min - extraOffset, m_Bounds.Max + extraOffset,
            color, ImMax(0.0f, m_Rounding + offset), c_AllRoundCornersFlags, thickness);
    }
}




//------------------------------------------------------------------------------
//
// Link
//
//------------------------------------------------------------------------------
void ed::Link::Draw(ImDrawList* drawList, DrawFlags flags)
{
    if (flags == None)
    {
        drawList->ChannelsSetCurrent(c_LinkChannel_Links);

        Draw(drawList, m_Color, 0.0f);
    }
    else if (flags & Selected)
    {
        const auto borderColor = Editor->GetColor(StyleColor_SelLinkBorder);

        drawList->ChannelsSetCurrent(c_LinkChannel_Selection);

        Draw(drawList, borderColor, 4.5f);
    }
    else if (flags & Hovered)
    {
        const auto borderColor = Editor->GetColor(StyleColor_HovLinkBorder);

        drawList->ChannelsSetCurrent(c_LinkChannel_Selection);

        Draw(drawList, borderColor, 2.0f);
    }
    else if (flags & Highlighted)
    {
        drawList->ChannelsSetCurrent(c_LinkChannel_Selection);

        Draw(drawList, m_HighlightColor, 3.5f);
    }
}

void ed::Link::Draw(ImDrawList* drawList, ImU32 color, float extraThickness) const
{
    if (!m_IsLive)
        return;

    if ((color >> 24) == 0)
        return;

    const float strokeThickness = m_Thickness + extraThickness;
    const float halfThickness   = strokeThickness * 0.5f;
    const float viewScale       = Editor ? Editor->GetCanvas().ViewScale() : 1.0f;
    const wire_geom::WireDrawLodParams drawLod = wire_geom::computeWireDrawLodParams(viewScale);

    if (m_Path.style == ::LinkStyle::Bezier && !m_Path.bezierSegments.empty())
    {
        drawList->PathClear();
        const auto& first = m_Path.bezierSegments.front();
        drawList->PathLineTo(ImVec2(first.p0.x, first.p0.y));
        for (const auto& seg : m_Path.bezierSegments)
            drawList->PathBezierCubicCurveTo(
                ImVec2(seg.p1.x, seg.p1.y),
                ImVec2(seg.p2.x, seg.p2.y),
                ImVec2(seg.p3.x, seg.p3.y),
                drawLod.bezierSegments);
        drawList->PathStroke(color, ImDrawFlags_None, strokeThickness);
    }
    else if (m_Path.polyline.size() >= 2)
    {
        const auto& pts = m_Path.polyline;
        const size_t n = pts.size();
        if (drawLod.simplified && drawLod.polylineMinCanvasStep > 0.0f)
        {
            const float minStepSq = drawLod.polylineMinCanvasStep * drawLod.polylineMinCanvasStep;
            drawList->PathClear();
            ImVec2 lastEmitted(pts[0].x, pts[0].y);
            drawList->PathLineTo(lastEmitted);
            for (size_t i = 1; i + 1 < n; ++i)
            {
                const ImVec2 pCurr(pts[i].x, pts[i].y);
                const float dx = pCurr.x - lastEmitted.x;
                const float dy = pCurr.y - lastEmitted.y;
                if (dx * dx + dy * dy >= minStepSq)
                {
                    drawList->PathLineTo(pCurr);
                    lastEmitted = pCurr;
                }
            }
            drawList->PathLineTo(ImVec2(pts[n - 1].x, pts[n - 1].y));
            drawList->PathStroke(color, ImDrawFlags_None, strokeThickness);
        }
        else
        {
            // Split PathStroke at sharp turns (> 120 deg, dot < -0.5) with a round cap so
            // ImGui's AddPolyline miter join never twists or thins hairpin/self-overlapping segments.
            drawList->PathClear();
            drawList->PathLineTo(ImVec2(pts[0].x, pts[0].y));
            for (size_t i = 1; i + 1 < n; ++i)
            {
                const ImVec2 pPrev(pts[i - 1].x, pts[i - 1].y);
                const ImVec2 pCurr(pts[i].x, pts[i].y);
                const ImVec2 pNext(pts[i + 1].x, pts[i + 1].y);
                drawList->PathLineTo(pCurr);

                const float dx1 = pCurr.x - pPrev.x;
                const float dy1 = pCurr.y - pPrev.y;
                const float dx2 = pNext.x - pCurr.x;
                const float dy2 = pNext.y - pCurr.y;
                const float l1Sq = dx1 * dx1 + dy1 * dy1;
                const float l2Sq = dx2 * dx2 + dy2 * dy2;
                if (l1Sq > 1e-6f && l2Sq > 1e-6f)
                {
                    const float cosTurn = (dx1 * dx2 + dy1 * dy2) / sqrtf(l1Sq * l2Sq);
                    if (cosTurn < -0.5f)
                    {
                        drawList->PathStroke(color, ImDrawFlags_None, strokeThickness);
                        drawList->AddCircleFilled(pCurr, strokeThickness * 0.5f, color, 8);
                        drawList->PathLineTo(pCurr);
                    }
                }
            }
            drawList->PathLineTo(ImVec2(pts[n - 1].x, pts[n - 1].y));
            drawList->PathStroke(color, ImDrawFlags_None, strokeThickness);
        }
    }
    else
    {
        return;
    }

    if (drawLod.simplified)
        return;

    const float startArrowSize  = (m_StartPin && m_StartPin->m_ArrowSize  > 0.0f) ? (m_StartPin->m_ArrowSize  + extraThickness) : 0.0f;
    const float startArrowWidth = (m_StartPin && m_StartPin->m_ArrowWidth > 0.0f) ? (m_StartPin->m_ArrowWidth + extraThickness) : 0.0f;
    const float endArrowSize    = (m_EndPin   && m_EndPin->m_ArrowSize    > 0.0f) ? (m_EndPin->m_ArrowSize    + extraThickness) : 0.0f;
    const float endArrowWidth   = (m_EndPin   && m_EndPin->m_ArrowWidth   > 0.0f) ? (m_EndPin->m_ArrowWidth   + extraThickness) : 0.0f;

    if (startArrowSize > 0.0f && m_Path.polyline.size() >= 2)
    {
        ImVec2 startDir;
        if (m_StartPin && m_StartPin->m_SnapLinkToDir)
            startDir = ImNormalized(m_StartPin->m_Dir);
        else
            startDir = ImNormalized(ImVec2(m_Path.polyline[1].x - m_Path.polyline[0].x,
                                           m_Path.polyline[1].y - m_Path.polyline[0].y));
        const ImVec2 startN(-startDir.y, startDir.x);
        const float halfWidth = startArrowWidth * 0.5f;
        const ImVec2 p0(m_Path.polyline.front().x, m_Path.polyline.front().y);
        const ImVec2 tip = p0 - startDir * startArrowSize;
        drawList->PathLineTo(p0 - startN * ImMax(halfWidth, halfThickness));
        drawList->PathLineTo(p0 + startN * ImMax(halfWidth, halfThickness));
        drawList->PathLineTo(tip);
        drawList->PathFillConvex(color);
    }

    if (endArrowSize > 0.0f && m_Path.polyline.size() >= 2)
    {
        const size_t n = m_Path.polyline.size();
        ImVec2 endDir;
        if (m_EndPin && m_EndPin->m_SnapLinkToDir)
            endDir = ImNormalized(-m_EndPin->m_Dir);
        else
            endDir = ImNormalized(ImVec2(m_Path.polyline[n - 1].x - m_Path.polyline[n - 2].x,
                                         m_Path.polyline[n - 1].y - m_Path.polyline[n - 2].y));
        const ImVec2 endN(-endDir.y, endDir.x);
        const float halfWidth = endArrowWidth * 0.5f;
        const ImVec2 pEnd(m_Path.polyline.back().x, m_Path.polyline.back().y);
        const ImVec2 tip = pEnd + endDir * endArrowSize;
        drawList->PathLineTo(pEnd + endN * ImMax(halfWidth, halfThickness));
        drawList->PathLineTo(pEnd - endN * ImMax(halfWidth, halfThickness));
        drawList->PathLineTo(tip);
        drawList->PathFillConvex(color);
    }
}

void ed::Link::DrawWaypoints(ImDrawList* drawList, const WaypointRef& hoveredWp, const WaypointRef& selectedWp) const
{
    if (!m_IsLive || m_Waypoints.empty())
        return;

    drawList->ChannelsSetCurrent(c_LinkChannel_Waypoints);

    const ImU32 fillNormal   = Editor->GetColor(StyleColor_WaypointHandle);
    const ImU32 borderNormal = Editor->GetColor(StyleColor_WaypointHandleBorder);
    const ImU32 fillHover    = Editor->GetColor(StyleColor_WaypointHandleHover);
    const ImU32 fillSelected = Editor->GetColor(StyleColor_WaypointHandleSelected);
    const int labelWpIdx     = GetValidLabelWaypointIndex();

    const float viewScale = Editor ? Editor->GetCanvas().ViewScale() : 1.0f;
    const bool hideUnfocusedWaypoints = (viewScale < wire_geom::kWireDrawLodThreshold);

    for (size_t i = 0; i < m_Waypoints.size(); ++i)
    {
        const int idx = static_cast<int>(i);
        // When the flow label is visible and anchored on this waypoint, the label pill acts as its handle.
        if (m_LabelVisible && idx == labelWpIdx)
            continue;

        const bool isHovered  = (hoveredWp.Link == m_ID && hoveredWp.Index == idx);
        const bool isSelected = (selectedWp.Link == m_ID && selectedWp.Index == idx);
        if (hideUnfocusedWaypoints && !isHovered && !isSelected)
            continue;

        const ImVec2 center(m_Waypoints[i].x, m_Waypoints[i].y);
        const float radius = (isHovered || isSelected) ? (c_WaypointHandleRadius + 1.0f) : c_WaypointHandleRadius;

        const ImU32 fillCol   = isSelected ? fillSelected : (isHovered ? fillHover : fillNormal);
        const ImU32 borderCol = isSelected ? fillSelected : borderNormal;

        if (isSelected)
            drawList->AddCircle(center, radius + 2.5f, fillSelected, 16, 1.5f);

        drawList->AddCircleFilled(center, radius, fillCol, 16);
        drawList->AddCircle(center, radius, borderCol, 16, 1.5f);
    }
}

void ed::Link::DrawLabel(ImDrawList* drawList, bool linkHovered, bool linkSelected, bool labelHovered, bool labelSelected) const
{
    if (!m_IsLive || !m_LabelVisible || m_LabelText.empty())
        return;

    drawList->ChannelsSetCurrent(c_LinkChannel_Labels);

    const auto& style = Editor->GetStyle();
    ImFont* font = style.LinkLabelFont ? style.LinkLabelFont : ImGui::GetFont();
    const float fontSize = (style.LinkLabelFontSize > 0.0f) ? style.LinkLabelFontSize : ImGui::GetFontSize();

    const bool hovered = linkHovered || labelHovered;
    const float alpha = ImClamp(m_LabelAlpha, 0.1f, 1.0f);
    const ImU32 bgCol = hovered
        ? Editor->GetColor(StyleColor_LinkLabelHoverBg, alpha)
        : Editor->GetColor(StyleColor_LinkLabelBg, alpha);
    ImU32 borderCol = labelSelected
        ? Editor->GetColor(StyleColor_WaypointHandleSelected, alpha)
        : (hovered
            ? Editor->GetColor(StyleColor_LinkLabelHoverBorder, alpha)
            : (linkSelected ? Editor->GetColor(StyleColor_SelLinkBorder, alpha)
                            : Editor->GetColor(StyleColor_LinkLabelBorder, alpha)));
    if (m_HasLabelBorderOverride && !hovered && !labelSelected)
        borderCol = m_LabelBorderOverride;
    const ImU32 textCol = Editor->GetColor(StyleColor_LinkLabelText, alpha);

    const float rounding = 3.0f;
    const float borderThickness = (labelSelected || labelHovered) ? 1.5f : 1.0f;
    drawList->AddRectFilled(m_LabelRect.Min, m_LabelRect.Max, bgCol, rounding);
    drawList->AddRect(m_LabelRect.Min, m_LabelRect.Max, borderCol, rounding, ImDrawFlags_None, borderThickness);

    const ImVec2 textSize = font
        ? font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, m_LabelText.c_str())
        : ImGui::CalcTextSize(m_LabelText.c_str());
    const ImVec2 textPos(
        m_LabelRect.Min.x + (m_LabelRect.GetWidth()  - textSize.x) * 0.5f,
        m_LabelRect.Min.y + (m_LabelRect.GetHeight() - textSize.y) * 0.5f);

    if (font)
        drawList->AddText(font, fontSize, textPos, textCol, m_LabelText.c_str());
    else
        drawList->AddText(textPos, textCol, m_LabelText.c_str());
}

void ed::Link::UpdateEndpoints()
{
    if (m_Waypoints.empty())
    {
        const auto line = m_StartPin->GetClosestLine(m_EndPin);
        m_Start = line.A;
        m_End   = line.B;
    }
    else
    {
        m_Start = m_StartPin->GetClosestPoint(ImVec2(m_Waypoints.front().x, m_Waypoints.front().y));
        m_End   = m_EndPin->GetClosestPoint(ImVec2(m_Waypoints.back().x, m_Waypoints.back().y));
    }
}

void ed::Link::UpdateGeometry(bool forceRecompute)
{
    if (!m_StartPin || !m_EndPin)
        return;

    const ::LinkStyle style = Editor ? Editor->GetConfig().LinkStyle : ::LinkStyle::Bezier;
    const float strength    = m_StartPin->m_Strength;
    const ImVec2 startDir   = m_StartPin->m_Dir;
    const ImVec2 endDir     = m_EndPin->m_Dir;

    if (!forceRecompute && m_HasCachedPath &&
        m_Start == m_CachedStart &&
        m_End == m_CachedEnd &&
        startDir == m_CachedStartDir &&
        endDir == m_CachedEndDir &&
        style == m_CachedStyle &&
        strength == m_CachedStrength)
    {
        return;
    }

    m_Path = wire_geom::computeWirePath(
        Vec2{m_Start.x, m_Start.y},
        Vec2{m_End.x, m_End.y},
        Vec2{startDir.x, startDir.y},
        Vec2{endDir.x, endDir.y},
        m_Waypoints,
        style,
        strength);

    m_CachedStart    = m_Start;
    m_CachedEnd      = m_End;
    m_CachedStartDir = startDir;
    m_CachedEndDir   = endDir;
    m_CachedStyle    = style;
    m_CachedStrength = strength;
    m_HasCachedPath  = true;
    ++m_GeometryVersion;
}

void ed::Link::UpdateLabelGeometry()
{
    if (!m_IsLive || m_LabelText.empty() || !Editor)
    {
        m_LabelVisible = false;
        m_LabelRect = ImRect();
        return;
    }

    const auto& style = Editor->GetStyle();
    const float viewScale = Editor->GetCanvas().ViewScale();
    const float effectiveZoom = (std::isfinite(viewScale) && viewScale > 0.0f) ? viewScale : 0.0f;
    if (m_Path.polyline.empty() || !std::isfinite(m_Path.totalLength) || m_Path.totalLength <= 1e-5f ||
        effectiveZoom < style.LinkLabelMinZoom ||
        m_Path.totalLength * effectiveZoom < style.LinkLabelMinScreenLength)
    {
        m_LabelVisible = false;
        m_LabelRect = ImRect();
        return;
    }

    const int validLabelWp = GetValidLabelWaypointIndex();
    const std::optional<size_t> optLabelWp = (validLabelWp >= 0)
        ? std::optional<size_t>(static_cast<size_t>(validLabelWp))
        : std::nullopt;

    ImFont* font = style.LinkLabelFont ? style.LinkLabelFont : ImGui::GetFont();
    const float fontSize = (style.LinkLabelFontSize > 0.0f) ? style.LinkLabelFontSize : ImGui::GetFontSize();
    const ImVec2 textSize = font
        ? font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, m_LabelText.c_str())
        : ImGui::CalcTextSize(m_LabelText.c_str());

    const float padX = 4.5f;
    const float padY = 1.0f;
    const ImVec2 halfSize(textSize.x * 0.5f + padX, textSize.y * 0.5f + padY);

    Rect startBounds{};
    Rect endBounds{};
    const Rect* startBoundsPtr = nullptr;
    const Rect* endBoundsPtr = nullptr;
    if (m_StartPin && m_StartPin->m_Node && !m_StartPin->m_Node->m_Bounds.IsInverted())
    {
        const ImRect& b = m_StartPin->m_Node->m_Bounds;
        startBounds = Rect{b.Min.x, b.Min.y, b.Max.x, b.Max.y};
        startBoundsPtr = &startBounds;
    }
    if (m_EndPin && m_EndPin->m_Node && !m_EndPin->m_Node->m_Bounds.IsInverted())
    {
        const ImRect& b = m_EndPin->m_Node->m_Bounds;
        endBounds = Rect{b.Min.x, b.Min.y, b.Max.x, b.Max.y};
        endBoundsPtr = &endBounds;
    }

    m_LabelAnchor = wire_geom::computeFlowLabelAnchor(
        m_Path,
        m_Waypoints,
        static_cast<size_t>(ImMax(0, m_LabelStaggerIndex)),
        viewScale,
        style.LinkLabelMinZoom,
        style.LinkLabelMinScreenLength,
        optLabelWp,
        Vec2{halfSize.x, halfSize.y},
        startBoundsPtr,
        endBoundsPtr);

    if (!m_LabelAnchor.visible)
    {
        m_LabelVisible = false;
        m_LabelRect = ImRect();
        return;
    }

    const ImVec2 center(m_LabelAnchor.position.x, m_LabelAnchor.position.y);
    m_LabelRect = ImRect(center - halfSize, center + halfSize);
    m_LabelVisible = true;
}

int ed::Link::FindInsertIndex(const ImVec2& point) const
{
    if (m_Path.polyline.size() < 2)
        return 0;

    const auto hit = wire_geom::hitTestWirePathPoint(m_Path, Vec2{point.x, point.y}, FLT_MAX);
    const size_t clamped = (hit.waypointSpan <= m_Waypoints.size()) ? hit.waypointSpan : m_Waypoints.size();
    return static_cast<int>(clamped);
}

ImCubicBezierPoints ed::Link::GetCurve() const
{
    if (m_Path.style == ::LinkStyle::Bezier && !m_Path.bezierSegments.empty())
    {
        const auto& seg = m_Path.bezierSegments.front();
        return ImCubicBezierPoints{
            ImVec2(seg.p0.x, seg.p0.y),
            ImVec2(seg.p1.x, seg.p1.y),
            ImVec2(seg.p2.x, seg.p2.y),
            ImVec2(seg.p3.x, seg.p3.y)
        };
    }

    auto easeLinkStrength = [](const ImVec2& a, const ImVec2& b, float strength)
    {
        const auto distanceX    = b.x - a.x;
        const auto distanceY    = b.y - a.y;
        const auto distance     = ImSqrt(distanceX * distanceX + distanceY * distanceY);
        const auto halfDistance = distance * 0.5f;

        if (halfDistance < strength)
            strength = strength * ImSin(IM_PI * 0.5f * halfDistance / strength);

        return strength;
    };

    const auto startStrength = easeLinkStrength(m_Start, m_End, m_StartPin->m_Strength);
    const auto   endStrength = easeLinkStrength(m_Start, m_End,   m_EndPin->m_Strength);
    const auto           cp0 = m_Start + m_StartPin->m_Dir * startStrength;
    const auto           cp1 =   m_End +   m_EndPin->m_Dir *   endStrength;

    ImCubicBezierPoints result;
    result.P0 = m_Start;
    result.P1 = cp0;
    result.P2 = cp1;
    result.P3 = m_End;

    return result;
}

bool ed::Link::TestHit(const ImVec2& point, float extraThickness) const
{
    if (!m_IsLive)
        return false;

    if (m_LabelVisible && m_LabelRect.Contains(point))
        return true;

    const auto hit = wire_geom::hitTestWirePathPoint(
        m_Path, Vec2{point.x, point.y}, m_Thickness + extraThickness);
    return hit.hit;
}

bool ed::Link::TestHit(const ImRect& rect, bool allowIntersect) const
{
    if (!m_IsLive)
        return false;

    return wire_geom::hitTestWirePathRect(
        m_Path, Rect{rect.Min.x, rect.Min.y, rect.Max.x, rect.Max.y}, allowIntersect);
}

ImRect ed::Link::GetBounds() const
{
    if (m_IsLive)
    {
        ImRect bounds(
            ImVec2(m_Path.bounds.min.x, m_Path.bounds.min.y),
            ImVec2(m_Path.bounds.max.x, m_Path.bounds.max.y));

        if (m_LabelVisible && !ImRect_IsEmpty(m_LabelRect))
            bounds.Add(m_LabelRect);

        if (bounds.GetWidth() == 0.0f)
        {
            bounds.Min.x -= 0.5f;
            bounds.Max.x += 0.5f;
        }

        if (bounds.GetHeight() == 0.0f)
        {
            bounds.Min.y -= 0.5f;
            bounds.Max.y += 0.5f;
        }

        return bounds;
    }
    else
        return ImRect();
}




//------------------------------------------------------------------------------
//
// Editor Context
//
//------------------------------------------------------------------------------
ed::EditorContext::EditorContext(const ax::NodeEditor::Config* config)
    : m_Config(config)
    , m_EditorActiveId(0)
    , m_IsFirstFrame(true)
    , m_IsFocused(false)
    , m_IsHovered(false)
    , m_IsHoveredWithoutOverlapp(false)
    , m_ShortcutsEnabled(true)
    , m_Style()
    , m_Nodes()
    , m_NodeMap()
    , m_Pins()
    , m_PinMap()
    , m_Links()
    , m_LinkMap()
    , m_SelectionId(1)
    , m_LastActiveLink(nullptr)
    , m_LastActiveLabelLink(nullptr)
    , m_LastActiveWaypoint()
    , m_LiveAnimations()
    , m_LiveAnimationIndices()
    , m_LastLiveAnimations()
    , m_Canvas()
    , m_IsCanvasVisible(false)
    , m_NodeBuilder(this)
    , m_CurrentAction(nullptr)
    , m_NavigateAction(this, m_Canvas)
    , m_DragAction(this)
    , m_SelectAction(this)
    , m_ContextMenuAction(this)
    , m_CreateItemAction(this)
    , m_DeleteItemsAction(this)
    , m_AnimationControllers{ &m_FlowAnimationController }
    , m_FlowAnimationController(this)
    , m_HoveredNode(0)
    , m_HoveredPin(0)
    , m_HoveredLink(0)
    , m_DoubleClickedNode(0)
    , m_DoubleClickedPin(0)
    , m_DoubleClickedLink(0)
    , m_DoubleClickedLinkPos(0, 0)
    , m_DoubleClickedLinkInsertIndex(-1)
    , m_HoveredWaypoint()
    , m_HoveredLabelLink(0)
    , m_SelectedWaypoint()
    , m_DoubleClickedWaypoint()
    , m_DeletedWaypoint()
    , m_BackgroundClickButtonIndex(-1)
    , m_BackgroundDoubleClickButtonIndex(-1)
    , m_IsInitialized(false)
    , m_DrawList(nullptr)
    , m_ExternalChannel(0)
{
}

ed::EditorContext::~EditorContext()
{
    m_FlowAnimationController.StopAll();
    m_NodeMap.clear();
    m_PinMap.clear();
    m_LinkMap.clear();
    for (auto link  : m_Links)  delete link.m_Object;
    for (auto pin   : m_Pins)   delete pin.m_Object;
    for (auto node  : m_Nodes)  delete node.m_Object;

    m_Splitter.ClearFreeMemory();
}

void ed::EditorContext::Begin(const char* id, const ImVec2& size)
{
    m_EditorActiveId = ImGui::GetID(id);
    ImGui::PushID(id);

    m_DragAction.ClearFrameDragState();
    m_DeletedWaypoint = WaypointRef{};

    auto availableContentSize = ImGui::GetContentRegionAvail();
    ImVec2 canvasSize = ImFloor(size);
    if (canvasSize.x <= 0.0f)
        canvasSize.x = ImMax(4.0f, availableContentSize.x);
    if (canvasSize.y <= 0.0f)
        canvasSize.y = ImMax(4.0f, availableContentSize.y);

    if (!m_IsInitialized)
    {
        // Cycle canvas so it initializes its widget rect before applying view state
        if (m_Canvas.Begin(id, canvasSize))
            m_Canvas.End();

        m_Canvas.SetView(m_NavigateAction.GetView());
        m_NavigateAction.m_VisibleRect = m_NavigateAction.GetViewRect();
        m_IsInitialized = true;
    }

    //ImGui::LogToClipboard();
    //Log("---- begin ----");

    m_Nodes.erase(std::remove_if(m_Nodes.begin(), m_Nodes.end(), [this](auto objectWrapper)
    {
        if (objectWrapper->m_DeleteOnNewFrame)
        {
            m_NodeMap.erase(objectWrapper.m_ID.Get());
            delete objectWrapper.m_Object;
            return true;
        }
        else
        {
            objectWrapper->Reset();
            return false;
        }
    }), m_Nodes.end());

    m_Pins.erase(std::remove_if(m_Pins.begin(), m_Pins.end(), [this](auto objectWrapper)
    {
        if (objectWrapper->m_DeleteOnNewFrame)
        {
            m_PinMap.erase(objectWrapper.m_ID.Get());
            delete objectWrapper.m_Object;
            return true;
        }
        else
        {
            objectWrapper->Reset();
            return false;
        }
    }), m_Pins.end());

    m_Links.erase(std::remove_if(m_Links.begin(), m_Links.end(), [this](auto objectWrapper)
    {
        if (objectWrapper->m_DeleteOnNewFrame)
        {
            m_FlowAnimationController.StopForLink(objectWrapper.m_Object);
            m_LinkMap.erase(objectWrapper.m_ID.Get());
            delete objectWrapper.m_Object;
            return true;
        }
        else
        {
            objectWrapper->Reset();
            return false;
        }
    }), m_Links.end());

    m_DrawList = ImGui::GetWindowDrawList();

    ImDrawList_SwapSplitter(m_DrawList, m_Splitter);
    m_ExternalChannel = m_DrawList->_Splitter._Current;

    if (m_CurrentAction && m_CurrentAction->IsDragging() && m_NavigateAction.MoveOverEdge(canvasSize))
    {
        auto& io = ImGui::GetIO();
        auto offset = m_NavigateAction.GetMoveScreenOffset();
        for (int i = 0; i < 5; ++i)
            io.MouseClickedPos[i] = io.MouseClickedPos[i] - offset;
    }
    else
        m_NavigateAction.StopMoveOverEdge();

    auto previousSize        = m_Canvas.Rect().GetSize();
    auto previousVisibleRect = m_Canvas.ViewRect();
    m_IsCanvasVisible = m_Canvas.Begin(id, canvasSize);

    //ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));
    //ImGui::BeginChild(id, size, false,
    //    ImGuiWindowFlags_NoMove |
    //    ImGuiWindowFlags_NoScrollbar |
    //    ImGuiWindowFlags_NoScrollWithMouse);

    m_IsFocused = ImGui::IsWindowFocused();

    //
    m_NavigateAction.SetWindow(m_Canvas.ViewRect().Min, m_Canvas.ViewRect().GetSize());

    // Handle canvas size change. Scale to Y axis, center on X.
    if (!ImRect_IsEmpty(previousVisibleRect) && previousSize != canvasSize)
    {
        m_NavigateAction.FinishNavigation();

        auto centerX            = (previousVisibleRect.Max.x + previousVisibleRect.Min.x) * 0.5f;
        auto centerY            = (previousVisibleRect.Max.y + previousVisibleRect.Min.y) * 0.5f;
        auto currentVisibleRect = m_Canvas.ViewRect();
        auto currentAspectRatio = currentVisibleRect.GetHeight() ? (currentVisibleRect.GetWidth() / currentVisibleRect.GetHeight()) : 0.0f;
        auto width              = previousVisibleRect.GetWidth();
        auto height             = previousVisibleRect.GetHeight();

        if (m_Config.CanvasSizeMode == ax::NodeEditor::CanvasSizeMode::FitVerticalView)
        {
            height  = previousVisibleRect.GetHeight();
            width   = height * currentAspectRatio;
        }
        else if (m_Config.CanvasSizeMode == ax::NodeEditor::CanvasSizeMode::FitHorizontalView)
        {
            width   = previousVisibleRect.GetWidth();
            height  = width / currentAspectRatio;
        }
        else if (m_Config.CanvasSizeMode == ax::NodeEditor::CanvasSizeMode::CenterOnly)
        {
            width  = currentVisibleRect.GetWidth();
            height = currentVisibleRect.GetHeight();
        }

        previousVisibleRect.Min.x = centerX - 0.5f * width;
        previousVisibleRect.Max.x = centerX + 0.5f * width;
        previousVisibleRect.Min.y = centerY - 0.5f * height;
        previousVisibleRect.Max.y = centerY + 0.5f * height;

        m_NavigateAction.NavigateTo(previousVisibleRect, Detail::NavigateAction::ZoomMode::Exact, 0.0f);
    }

    m_Canvas.SetView(m_NavigateAction.GetView());

    // #debug #clip
    //ImGui::Text("CLIP = { x=%g y=%g w=%g h=%g r=%g b=%g }",
    //    clipMin.x, clipMin.y, clipMax.x - clipMin.x, clipMax.y - clipMin.y, clipMax.x, clipMax.y);

    // Reserve channels for background and links
    ImDrawList_ChannelsGrow(m_DrawList, c_NodeStartChannel);

    if (HasSelectionChanged())
        ++m_SelectionId;

    m_LastSelectedObjects = m_SelectedObjects;
}

void ed::EditorContext::End()
{
    //auto& io          = ImGui::GetIO();
    auto  control     = BuildControl(m_CurrentAction && m_CurrentAction->IsDragging()); // NavigateAction.IsMovingOverEdge()
    //auto& editorStyle = GetStyle();

    m_HoveredNode             = control.HotNode && m_CurrentAction == nullptr ? control.HotNode->m_ID : 0;
    m_HoveredPin              = control.HotPin  && m_CurrentAction == nullptr ? control.HotPin->m_ID  : 0;
    m_HoveredLink             = control.HotLink && m_CurrentAction == nullptr ? control.HotLink->m_ID : 0;
    m_HoveredWaypoint         = control.HotWaypoint.IsValid() && m_CurrentAction == nullptr ? control.HotWaypoint : WaypointRef{};
    m_HoveredLabelLink        = control.HotLabelLink && m_CurrentAction == nullptr ? control.HotLabelLink->m_ID : LinkId::Invalid;
    m_DoubleClickedNode       = control.DoubleClickedNode ? control.DoubleClickedNode->m_ID : 0;
    m_DoubleClickedPin        = control.DoubleClickedPin  ? control.DoubleClickedPin->m_ID  : 0;
    m_DoubleClickedLink       = control.DoubleClickedLink ? control.DoubleClickedLink->m_ID : 0;
    m_DoubleClickedLinkPos         = control.DoubleClickedLinkPos;
    m_DoubleClickedLinkInsertIndex = control.DoubleClickedLinkInsertIndex;
    m_DoubleClickedWaypoint        = control.DoubleClickedWaypoint;
    m_BackgroundClickButtonIndex       = control.BackgroundClickButtonIndex;
    m_BackgroundDoubleClickButtonIndex = control.BackgroundDoubleClickButtonIndex;

    // Validate selected waypoint against live link & current waypoint count
    if (m_SelectedWaypoint.IsValid())
    {
        auto selLink = FindLink(m_SelectedWaypoint.Link);
        if (!selLink || !selLink->m_IsLive ||
            m_SelectedWaypoint.Index < 0 ||
            static_cast<size_t>(m_SelectedWaypoint.Index) >= selLink->m_Waypoints.size())
        {
            m_SelectedWaypoint = WaypointRef{};
        }
    }

    //if (DoubleClickedNode) LOG_TRACE(0, "DOUBLE CLICK NODE: %d", DoubleClickedNode);
    //if (DoubleClickedPin)  LOG_TRACE(0, "DOUBLE CLICK PIN:  %d", DoubleClickedPin);
    //if (DoubleClickedLink) LOG_TRACE(0, "DOUBLE CLICK LINK: %d", DoubleClickedLink);
    //if (BackgroundDoubleClicked) LOG_TRACE(0, "DOUBLE CLICK BACKGROUND", DoubleClickedLink);

    const bool isSelecting = m_CurrentAction && m_CurrentAction->AsSelect() != nullptr;

    // Draw nodes
    for (auto node : m_Nodes)
        if (node->m_IsLive && node->IsVisible())
            node->Draw(m_DrawList);

    // Draw links
    for (auto link : m_Links)
        if (link->m_IsLive && link->IsVisible())
            link->Draw(m_DrawList);

    // Highlight selected objects
    {
        auto selectedObjects = &m_SelectedObjects;
        if (auto selectAction = m_CurrentAction ? m_CurrentAction->AsSelect() : nullptr)
            selectedObjects = &selectAction->m_CandidateObjects;

        for (auto selectedObject : *selectedObjects)
        {
            if (selectedObject->IsVisible())
                selectedObject->Draw(m_DrawList, Object::Selected);
        }

        // Highlight adjacent links
        static auto isLinkHighlightedForPin = [](const Pin& pin)
        {
            return pin.m_Node->m_HighlightConnectedLinks && pin.m_Node->m_IsSelected;
        };

        for (auto& link : m_Links)
        {
            if (!link->m_IsLive || !link->IsVisible())
                continue;

            auto isLinkHighlighted = isLinkHighlightedForPin(*link->m_StartPin) || isLinkHighlightedForPin(*link->m_EndPin);
            if (!isLinkHighlighted)
                continue;

            link->Draw(m_DrawList, Object::Highlighted);
        }
    }

    if (!isSelecting)
    {
        auto hoveredObject = control.HotObject;
        if (auto dragAction = m_CurrentAction ? m_CurrentAction->AsDrag() : nullptr)
            hoveredObject = dragAction->m_DraggedObject;

        if (hoveredObject && !IsSelected(hoveredObject) && hoveredObject->IsVisible())
            hoveredObject->Draw(m_DrawList, Object::Hovered);
    }

    // Draw animations
    for (auto controller : m_AnimationControllers)
        controller->Draw(m_DrawList);

    // Draw waypoint handles (for hovered/selected/dragged links) and connection flow labels
    {
        const WaypointRef activeHoverWp = m_DragAction.IsDraggingWaypoint()
            ? m_DragAction.m_DraggedWaypoint
            : (isSelecting ? WaypointRef{} : control.HotWaypoint);

        for (auto link : m_Links)
        {
            if (!link->m_IsLive || !link->IsVisible())
                continue;

            const bool isSelectedLink = IsSelected(link);
            const bool isHoveredLink  = !isSelecting && (control.HotLink == link);
            const bool showWaypoints  = !link->m_Waypoints.empty() && (
                isSelectedLink ||
                isHoveredLink ||
                (m_SelectedWaypoint.Link == link->m_ID) ||
                (activeHoverWp.Link == link->m_ID) ||
                m_DragAction.IsDraggingWaypoint(link->m_ID));

            if (showWaypoints)
                link->DrawWaypoints(m_DrawList, activeHoverWp, m_SelectedWaypoint);

            if (link->m_LabelVisible && !link->m_LabelText.empty())
            {
                const int labelWpIdx = link->GetValidLabelWaypointIndex();
                const bool labelHovered = !isSelecting && (
                    (control.HotLabelLink == link) ||
                    (m_DragAction.IsDraggingWaypoint(link->m_ID) && m_DragAction.m_IsDraggingNewWaypoint) ||
                    (labelWpIdx >= 0 && activeHoverWp.Link == link->m_ID && activeHoverWp.Index == labelWpIdx));
                const bool labelSelected = (
                    labelWpIdx >= 0 &&
                    m_SelectedWaypoint.Link == link->m_ID &&
                    m_SelectedWaypoint.Index == labelWpIdx);
                link->DrawLabel(m_DrawList, isHoveredLink, isSelectedLink, labelHovered, labelSelected);
            }
        }
    }

    if (m_CurrentAction && !m_CurrentAction->Process(control))
        m_CurrentAction = nullptr;

    if (m_NavigateAction.m_IsActive)
        m_NavigateAction.Process(control);
    else
        m_NavigateAction.Accept(control);

    if (nullptr == m_CurrentAction)
    {
        EditorAction* possibleAction   = nullptr;

        auto accept = [&possibleAction, &control](EditorAction& action)
        {
            auto result = action.Accept(control);

            if (result == EditorAction::True)
                return true;
            else if (/*!possibleAction &&*/ result == EditorAction::Possible)
                possibleAction = &action;
            else if (result == EditorAction::Possible)
                action.Reject();

            return false;
        };

        if (accept(m_ContextMenuAction))
            m_CurrentAction = &m_ContextMenuAction;
        else if (accept(m_DragAction))
            m_CurrentAction = &m_DragAction;
        else if (accept(m_CreateItemAction))
            m_CurrentAction = &m_CreateItemAction;
        else if (accept(m_DeleteItemsAction))
            m_CurrentAction = &m_DeleteItemsAction;
        else if (accept(m_SelectAction))
            m_CurrentAction = &m_SelectAction;

        if (possibleAction)
            ImGui::SetMouseCursor(possibleAction->GetCursor());

        if (m_CurrentAction && possibleAction)
            possibleAction->Reject();
    }

    if (m_CurrentAction)
        ImGui::SetMouseCursor(m_CurrentAction->GetCursor());
    else if (control.HotWaypoint.IsValid() || control.HotLabelLink != nullptr)
        ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);

    // Draw selection rectangle
    m_SelectAction.Draw(m_DrawList);

    if (control.ActiveNode &&
        (ImGui::IsMouseDown(m_Config.DragButtonIndex) || ImGui::IsMouseDown(m_Config.SelectButtonIndex)))
    {
        // Bring active node to front
        auto activeNodeIt = std::find(m_Nodes.begin(), m_Nodes.end(), control.ActiveNode);
        std::rotate(activeNodeIt, activeNodeIt + 1, m_Nodes.end());
    }

    // Apply Z order
    std::stable_sort(m_Nodes.begin(), m_Nodes.end(), [](const auto& lhs, const auto& rhs)
    {
        return lhs->m_ZPosition < rhs->m_ZPosition;
    });

# if 1
    // Every node has few channels assigned. Grow channel list
    // to hold twice as much of channels and place them in
    // node drawing order.
    {
        auto liveNodeCount = static_cast<int>(std::count_if(m_Nodes.begin(), m_Nodes.end(), [](Node* node) { return node->m_IsLive; }));

        // Reserve additional channels for sorted list of channels (+1 for canvas overlay)
        auto nodeChannelCount = m_DrawList->_Splitter._Count;
        ImDrawList_ChannelsGrow(m_DrawList, m_DrawList->_Splitter._Count + c_ChannelsPerNode * liveNodeCount + c_LinkChannelCount + 1);

        int targetChannel = nodeChannelCount;

        auto copyNode = [this, &targetChannel](Node* node)
        {
            if (!node->m_IsLive)
                return;

            for (int i = 0; i < c_ChannelsPerNode; ++i)
                ImDrawList_SwapChannels(m_DrawList, node->m_Channel + i, targetChannel + i);

            node->m_Channel = targetChannel;
            targetChannel += c_ChannelsPerNode;
        };

        // Copy links
        for (int i = 0; i < c_LinkChannelCount; ++i, ++targetChannel)
            ImDrawList_SwapChannels(m_DrawList, c_LinkStartChannel + i, targetChannel);

        // Copy nodes
        std::for_each(m_Nodes.begin(), m_Nodes.end(), copyNode);

        // Copy canvas-space overlay above all links and nodes
        ImDrawList_SwapChannels(m_DrawList, c_UserChannel_CanvasOverlay, targetChannel++);
    }
# endif

    // ImGui::PopClipRect();

    // Draw grid
# if 1 // #FIXME
    {
        m_DrawList->ChannelsSetCurrent(c_UserChannel_Grid);

        ImVec2 VIEW_POS  = m_Canvas.ViewRect().Min;
        ImVec2 VIEW_SIZE = m_Canvas.ViewRect().GetSize();

        m_DrawList->AddRectFilled(VIEW_POS, VIEW_POS + VIEW_SIZE, GetColor(StyleColor_Bg));

        if (m_Config.ShowGrid && m_Canvas.ViewScale() >= wire_geom::kFlowLodMarkerMinZoom)
        {
            ImU32 GRID_COLOR = GetColor(StyleColor_Grid, ImClamp(m_Canvas.ViewScale() * m_Canvas.ViewScale(), 0.0f, 1.0f));
            if ((GRID_COLOR & IM_COL32_A_MASK) != 0)
            {
                ImVec2 offset    = m_Canvas.ViewOrigin() * (1.0f / m_Canvas.ViewScale());
                const float gridStep = grid_snap::computeVisualGridStep(m_Config.GridSnapSize);
                float GRID_SX    = gridStep;
                float GRID_SY    = gridStep;

                for (float x = fmodf(offset.x, GRID_SX); x < VIEW_SIZE.x; x += GRID_SX)
                    m_DrawList->AddLine(ImVec2(x, 0.0f) + VIEW_POS, ImVec2(x, VIEW_SIZE.y) + VIEW_POS, GRID_COLOR);
                for (float y = fmodf(offset.y, GRID_SY); y < VIEW_SIZE.y; y += GRID_SY)
                    m_DrawList->AddLine(ImVec2(0.0f, y) + VIEW_POS, ImVec2(VIEW_SIZE.x, y) + VIEW_POS, GRID_COLOR);
            }
        }
    }
# endif

# if 0
    {
        auto userChannel = drawList->_Splitter._Count;
        auto channelsToCopy = c_UserLayersCount;
        ImDrawList_ChannelsGrow(drawList, userChannel + channelsToCopy);
        for (int i = 0; i < channelsToCopy; ++i)
            ImDrawList_SwapChannels(drawList, userChannel + i, c_UserLayerChannelStart + i);
    }
# endif

# if 0
    {
        auto preOffset  = ImVec2(0, 0);
        auto postOffset = m_OldCanvas.WindowScreenPos + m_OldCanvas.ClientOrigin;
        auto scale      = m_OldCanvas.Zoom;

        ImDrawList_TransformChannels(drawList,                        0,                            1, preOffset, scale, postOffset);
        ImDrawList_TransformChannels(drawList, c_BackgroundChannelStart, drawList->_ChannelsCount - 1, preOffset, scale, postOffset);

        auto clipTranslation = m_OldCanvas.WindowScreenPos - m_OldCanvas.FromScreen(m_OldCanvas.WindowScreenPos);
        ImGui::PushClipRect(m_OldCanvas.WindowScreenPos + ImVec2(1, 1), m_OldCanvas.WindowScreenPos + m_OldCanvas.WindowScreenSize - ImVec2(1, 1), false);
        ImDrawList_TranslateAndClampClipRects(drawList,                        0,                            1, clipTranslation);
        ImDrawList_TranslateAndClampClipRects(drawList, c_BackgroundChannelStart, drawList->_ChannelsCount - 1, clipTranslation);
        ImGui::PopClipRect();

        // #debug: Static grid in local space
        //for (float x = 0; x < Canvas.WindowScreenSize.x; x += 100)
        //    drawList->AddLine(ImVec2(x, 0.0f) + Canvas.WindowScreenPos, ImVec2(x, Canvas.WindowScreenSize.y) + Canvas.WindowScreenPos, IM_COL32(255, 0, 0, 128));
        //for (float y = 0; y < Canvas.WindowScreenSize.y; y += 100)
        //    drawList->AddLine(ImVec2(0.0f, y) + Canvas.WindowScreenPos, ImVec2(Canvas.WindowScreenSize.x, y) + Canvas.WindowScreenPos, IM_COL32(255, 0, 0, 128));
    }
# endif

# if 1
    // Move user and hint channels to top
    {
        // Clip plane is transformed to global space.
        // These channels already have clip planes in global space, so
        // we move them to clip plane. Batch transformation in canvas
        // will bring them back to global space.
        auto preTransformClipRect = [this](int channelIndex)
        {
            ImDrawChannel& channel = m_DrawList->_Splitter._Channels[channelIndex];
            for (ImDrawCmd& cmd : channel._CmdBuffer)
            {
                auto a = ToCanvas(ImVec2(cmd.ClipRect.x, cmd.ClipRect.y));
                auto b = ToCanvas(ImVec2(cmd.ClipRect.z, cmd.ClipRect.w));
                cmd.ClipRect = ImVec4(a.x, a.y, b.x, b.y);
            }
        };

        m_DrawList->ChannelsSetCurrent(0);

        auto channelCount = m_DrawList->_Splitter._Count;
        ImDrawList_ChannelsGrow(m_DrawList, channelCount + 1);
        ImDrawList_SwapChannels(m_DrawList, c_UserChannel_Content, channelCount + 0);

        preTransformClipRect(channelCount + 0);
    }
# endif

    UpdateAnimations();

    m_DrawList->ChannelsMerge();

    // #debug
    // drawList->AddRectFilled(ImVec2(-10.0f, -10.0f), ImVec2(10.0f, 10.0f), IM_COL32(255, 0, 255, 255));

    // ImGui::EndChild();
    // ImGui::PopStyleColor();
    if (m_IsCanvasVisible)
        m_Canvas.End();

    ImDrawList_SwapSplitter(m_DrawList, m_Splitter);

    // Draw border
    {
        auto& style = ImGui::GetStyle();
        auto borderShadoColor = style.Colors[ImGuiCol_BorderShadow];
        auto borderColor = style.Colors[ImGuiCol_Border];
        m_DrawList->AddRect(m_Canvas.Rect().Min + ImVec2(1, 1), m_Canvas.Rect().Max - ImVec2(1, 1), ImColor(borderShadoColor));
        m_DrawList->AddRect(m_Canvas.Rect().Min, m_Canvas.Rect().Max, ImColor(borderColor));
    }

    // #metrics
    // ShowMetrics(control);

    ImGui::PopID();

    m_DrawList = nullptr;
    m_IsFirstFrame = false;
}

bool ed::EditorContext::DoLink(LinkId id, PinId startPinId, PinId endPinId, ImU32 color, float thickness, std::span<const ImVec2> waypoints)
{
    auto startPin = FindPin(startPinId);
    auto endPin   = FindPin(endPinId);

    if (!startPin || !startPin->m_IsLive || !endPin || !endPin->m_IsLive)
        return false;

    startPin->m_HasConnection = true;
      endPin->m_HasConnection = true;

    auto link           = GetLink(id);
    link->m_StartPin      = startPin;
    link->m_EndPin        = endPin;
    link->m_Color         = color;
    link->m_HighlightColor= GetColor(StyleColor_HighlightLinkBorder);
    link->m_Thickness     = thickness;
    link->m_IsLive        = true;

    bool waypointsChanged = (link->m_Waypoints.size() != waypoints.size());
    if (!waypointsChanged)
    {
        for (size_t i = 0; i < waypoints.size(); ++i)
        {
            if (link->m_Waypoints[i].x != waypoints[i].x ||
                link->m_Waypoints[i].y != waypoints[i].y)
            {
                waypointsChanged = true;
                break;
            }
        }
    }
    if (waypointsChanged)
    {
        link->m_Waypoints.resize(waypoints.size());
        for (size_t i = 0; i < waypoints.size(); ++i)
            link->m_Waypoints[i] = Vec2{waypoints[i].x, waypoints[i].y};
    }

    link->UpdateEndpoints();
    link->UpdateGeometry(waypointsChanged);

    return true;
}

void ed::EditorContext::SetLinkLabel(LinkId id, const char* text, int staggerIndex, float alpha, const ImVec4* borderOverride, int labelWaypointIndex)
{
    auto link = FindLink(id);
    if (!link || !link->m_IsLive)
        return;

    link->m_LabelText = (text != nullptr) ? text : "";
    link->m_LabelStaggerIndex = staggerIndex;
    link->m_LabelWaypointIndex = labelWaypointIndex;
    link->m_LabelAlpha = alpha;
    if (borderOverride != nullptr)
    {
        link->m_HasLabelBorderOverride = true;
        link->m_LabelBorderOverride = ImColor(*borderOverride);
    }
    else
    {
        link->m_HasLabelBorderOverride = false;
        link->m_LabelBorderOverride = 0;
    }

    link->UpdateLabelGeometry();
}

void ed::EditorContext::SetNodeZPosition(NodeId nodeId, float z)
{
    auto node = FindNode(nodeId);
    if (!node)
    {
        node = CreateNode(nodeId);
        node->m_IsLive = false;
    }

    node->m_ZPosition = z;
}

float ed::EditorContext::GetNodeZPosition(NodeId nodeId)
{
    auto node = FindNode(nodeId);
    if (!node)
        return 0.0f;

    return node->m_ZPosition;
}

void ed::EditorContext::GetViewState(ImVec2* scroll, float* zoom) const
{
    if (scroll)
        *scroll = m_NavigateAction.m_Scroll;
    if (zoom)
        *zoom = m_NavigateAction.m_Zoom;
}

void ed::EditorContext::SetViewState(const ImVec2& scroll, float zoom)
{
    m_NavigateAction.StopNavigation();
    m_NavigateAction.m_Scroll = (std::isfinite(scroll.x) && std::isfinite(scroll.y)) ? scroll : ImVec2(0.0f, 0.0f);
    m_NavigateAction.m_Zoom   = (std::isfinite(zoom) && zoom > 0.0f) ? zoom : 1.0f;
    m_Canvas.SetView(m_NavigateAction.GetView());
    m_NavigateAction.m_VisibleRect = m_NavigateAction.GetViewRect();
}

void ed::EditorContext::ResetTransientState()
{
    ClearSelection();
    m_LastSelectedObjects.clear();
    ++m_SelectionId;

    m_HoveredNode = NodeId::Invalid;
    m_HoveredPin = PinId::Invalid;
    m_HoveredLink = LinkId::Invalid;
    m_DoubleClickedNode = NodeId::Invalid;
    m_DoubleClickedPin = PinId::Invalid;
    m_DoubleClickedLink = LinkId::Invalid;
    m_DoubleClickedLinkPos = ImVec2(0, 0);
    m_DoubleClickedLinkInsertIndex = -1;
    m_HoveredWaypoint = WaypointRef{};
    m_HoveredLabelLink = LinkId::Invalid;
    m_SelectedWaypoint = WaypointRef{};
    m_DoubleClickedWaypoint = WaypointRef{};
    m_DeletedWaypoint = WaypointRef{};
    m_BackgroundClickButtonIndex = -1;
    m_BackgroundDoubleClickButtonIndex = -1;
    m_LastActiveLink = nullptr;
    m_LastActiveLabelLink = nullptr;
    m_LastActiveWaypoint = WaypointRef{};

    m_CurrentAction = nullptr;
    m_NavigateAction.StopNavigation();
    m_NavigateAction.StopMoveOverEdge();
    m_NavigateAction.m_IsActive = false;
    m_DragAction.Reset();
    m_SelectAction.Reset();
    m_ContextMenuAction.Reset();
    m_CreateItemAction.Reset();
    m_DeleteItemsAction.Reset();

    auto liveAnimations = m_LiveAnimations;
    for (auto* anim : liveAnimations)
    {
        if (anim)
            anim->Stop();
    }
    m_LiveAnimations.clear();
    m_LiveAnimationIndices.clear();
    m_LastLiveAnimations.clear();
}

int ed::EditorContext::QueryDraggedNodes(DraggedNode* outNodes, int maxCount, bool* outFinished) const
{
    return m_DragAction.QueryDraggedNodes(outNodes, maxCount, outFinished);
}

bool ed::EditorContext::QueryDraggedWaypoint(DraggedWaypoint* outWaypoint, bool* outFinished) const
{
    return m_DragAction.QueryDraggedWaypoint(outWaypoint, outFinished);
}

bool ed::EditorContext::QueryDeletedWaypoint(LinkId* outLinkId, int* outIndex) const
{
    if (!m_DeletedWaypoint.IsValid())
        return false;
    if (outLinkId) *outLinkId = m_DeletedWaypoint.Link;
    if (outIndex)  *outIndex  = m_DeletedWaypoint.Index;
    return true;
}

bool ed::EditorContext::GetHoveredWaypoint(LinkId* outLinkId, int* outIndex) const
{
    if (!m_HoveredWaypoint.IsValid())
        return false;
    if (outLinkId) *outLinkId = m_HoveredWaypoint.Link;
    if (outIndex)  *outIndex  = m_HoveredWaypoint.Index;
    return true;
}

bool ed::EditorContext::GetHoveredLinkLabel(LinkId* outLinkId) const
{
    if (m_HoveredLabelLink == LinkId::Invalid)
        return false;
    if (outLinkId) *outLinkId = m_HoveredLabelLink;
    return true;
}

bool ed::EditorContext::GetSelectedWaypoint(LinkId* outLinkId, int* outIndex) const
{
    if (!HasValidSelectedWaypoint())
        return false;
    if (outLinkId) *outLinkId = m_SelectedWaypoint.Link;
    if (outIndex)  *outIndex  = m_SelectedWaypoint.Index;
    return true;
}

void ed::EditorContext::SelectWaypoint(LinkId linkId, int index)
{
    auto link = FindLink(linkId);
    if (!link || !link->m_IsLive || index < 0 || static_cast<size_t>(index) >= link->m_Waypoints.size())
    {
        m_SelectedWaypoint = WaypointRef{};
        return;
    }
    m_SelectedWaypoint = WaypointRef{ linkId, index };
}

void ed::EditorContext::ClearSelectedWaypoint()
{
    m_SelectedWaypoint = WaypointRef{};
}

bool ed::EditorContext::HasValidSelectedWaypoint() const
{
    if (!m_SelectedWaypoint.IsValid())
        return false;
    for (const auto& wrapper : m_Links)
    {
        if (wrapper.m_ID == m_SelectedWaypoint.Link)
        {
            const Link* link = wrapper.m_Object;
            return link && link->m_IsLive &&
                   m_SelectedWaypoint.Index >= 0 &&
                   static_cast<size_t>(m_SelectedWaypoint.Index) < link->m_Waypoints.size();
        }
    }
    return false;
}

void ed::EditorContext::RequestDeleteWaypoint(const WaypointRef& wp)
{
    m_DeletedWaypoint = wp;
    m_SelectedWaypoint = WaypointRef{};
}

bool ed::EditorContext::GetDoubleClickedWaypoint(LinkId* outLinkId, int* outIndex) const
{
    if (!m_DoubleClickedWaypoint.IsValid())
        return false;
    if (outLinkId) *outLinkId = m_DoubleClickedWaypoint.Link;
    if (outIndex)  *outIndex  = m_DoubleClickedWaypoint.Index;
    return true;
}

bool ed::EditorContext::GetDoubleClickedLinkInfo(LinkId* outLinkId, ImVec2* outCanvasPos, int* outInsertIndex) const
{
    if (m_DoubleClickedLink == LinkId::Invalid)
        return false;
    if (outLinkId)      *outLinkId      = m_DoubleClickedLink;
    if (outCanvasPos)   *outCanvasPos   = m_DoubleClickedLinkPos;
    if (outInsertIndex) *outInsertIndex = m_DoubleClickedLinkInsertIndex;
    return true;
}

void ed::EditorContext::ClearSelection()
{
    for (auto& object : m_SelectedObjects)
        object->m_IsSelected = false;

    m_SelectedObjects.clear();
    m_SelectedWaypoint = WaypointRef{};
}

void ed::EditorContext::SelectObject(Object* object)
{
    if (object && object->AsNode())
        m_SelectedWaypoint = WaypointRef{};
    m_SelectedObjects.push_back(object);
    object->m_IsSelected = true;
}

void ed::EditorContext::DeselectObject(Object* object)
{
    auto objectIt = std::find(m_SelectedObjects.begin(), m_SelectedObjects.end(), object);
    if (objectIt == m_SelectedObjects.end())
        return;

    if (object)
    {
        if (auto* link = object->AsLink(); link && m_SelectedWaypoint.Link == link->m_ID)
            m_SelectedWaypoint = WaypointRef{};
    }

    object->m_IsSelected = false;
    m_SelectedObjects.erase(objectIt);
}

void ed::EditorContext::SetSelectedObject(Object* object)
{
    ClearSelection();
    SelectObject(object);
}

void ed::EditorContext::ToggleObjectSelection(Object* object)
{
    if (IsSelected(object))
        DeselectObject(object);
    else
        SelectObject(object);
}

bool ed::EditorContext::IsSelected(Object* object)
{
    return object && object->m_IsSelected;
    // return std::find(m_SelectedObjects.begin(), m_SelectedObjects.end(), object) != m_SelectedObjects.end();
}

const ed::vector<ed::Object*>& ed::EditorContext::GetSelectedObjects()
{
    return m_SelectedObjects;
}

bool ed::EditorContext::IsAnyNodeSelected()
{
    for (auto object : m_SelectedObjects)
        if (object->AsNode())
            return true;

    return false;
}

bool ed::EditorContext::IsAnyLinkSelected()
{
    for (auto object : m_SelectedObjects)
        if (object->AsLink())
            return true;

    return false;
}

bool ed::EditorContext::HasSelectionChanged()
{
    return m_LastSelectedObjects != m_SelectedObjects;
}

ed::Node* ed::EditorContext::FindNodeAt(const ImVec2& p)
{
    for (auto node : m_Nodes)
        if (node->TestHit(p))
            return node;

    return nullptr;
}

void ed::EditorContext::FindNodesInRect(const ImRect& r, vector<Node*>& result, bool append, bool includeIntersecting)
{
    if (!append)
        result.resize(0);

    if (ImRect_IsEmpty(r))
        return;

    for (auto node : m_Nodes)
        if (node->TestHit(r, includeIntersecting))
            result.push_back(node);
}

void ed::EditorContext::FindLinksInRect(const ImRect& r, vector<Link*>& result, bool append)
{
    if (!append)
        result.resize(0);

    if (ImRect_IsEmpty(r))
        return;

    for (auto link : m_Links)
        if (link->TestHit(r))
            result.push_back(link);
}

bool ed::EditorContext::HasAnyLinks(NodeId nodeId) const
{
    for (auto link : m_Links)
    {
        if (!link->m_IsLive)
            continue;

        if (link->m_StartPin->m_Node->m_ID == nodeId || link->m_EndPin->m_Node->m_ID == nodeId)
            return true;
    }

    return false;
}

bool ed::EditorContext::HasAnyLinks(PinId pinId) const
{
    for (auto link : m_Links)
    {
        if (!link->m_IsLive)
            continue;

        if (link->m_StartPin->m_ID == pinId || link->m_EndPin->m_ID == pinId)
            return true;
    }

    return false;
}

int ed::EditorContext::BreakLinks(NodeId nodeId)
{
    int result = 0;
    for (auto link : m_Links)
    {
        if (!link->m_IsLive)
            continue;

        if (link->m_StartPin->m_Node->m_ID == nodeId || link->m_EndPin->m_Node->m_ID == nodeId)
        {
            if (GetItemDeleter().Add(link))
                ++result;
        }
    }
    return result;
}

int ed::EditorContext::BreakLinks(PinId pinId)
{
    int result = 0;
    for (auto link : m_Links)
    {
        if (!link->m_IsLive)
            continue;

        if (link->m_StartPin->m_ID == pinId || link->m_EndPin->m_ID == pinId)
        {
            if (GetItemDeleter().Add(link))
                ++result;
        }
    }
    return result;
}

void ed::EditorContext::FindLinksForNode(NodeId nodeId, vector<Link*>& result, bool add)
{
    if (!add)
        result.clear();

    for (auto link : m_Links)
    {
        if (!link->m_IsLive)
            continue;

        if (link->m_StartPin->m_Node->m_ID == nodeId || link->m_EndPin->m_Node->m_ID == nodeId)
            result.push_back(link);
    }
}

bool ed::EditorContext::PinHadAnyLinks(PinId pinId)
{
    auto pin = FindPin(pinId);
    if (!pin || !pin->m_IsLive)
        return false;

    return pin->m_HasConnection || pin->m_HadConnection;
}

void ed::EditorContext::NotifyLinkDeleted(Link* link)
{
    m_FlowAnimationController.StopForLink(link);
    if (m_LastActiveLink == link)
        m_LastActiveLink = nullptr;
    if (m_LastActiveLabelLink == link)
        m_LastActiveLabelLink = nullptr;
    if (link && m_LastActiveWaypoint.Link == link->m_ID)
        m_LastActiveWaypoint = WaypointRef{};
    if (link && m_SelectedWaypoint.Link == link->m_ID)
        m_SelectedWaypoint = WaypointRef{};
}

void ed::EditorContext::Suspend(SuspendFlags flags)
{
    IM_ASSERT(m_DrawList != nullptr && "Suspend was called outiside of Begin/End.");
    auto lastChannel = m_DrawList->_Splitter._Current;
    m_DrawList->ChannelsSetCurrent(m_ExternalChannel);
    if (m_IsCanvasVisible)
        m_Canvas.Suspend();
    m_DrawList->ChannelsSetCurrent(lastChannel);
    if ((flags & SuspendFlags::KeepSplitter) != SuspendFlags::KeepSplitter)
        ImDrawList_SwapSplitter(m_DrawList, m_Splitter);
}

void ed::EditorContext::Resume(SuspendFlags flags)
{
    IM_ASSERT(m_DrawList != nullptr && "Reasume was called outiside of Begin/End.");
    if ((flags & SuspendFlags::KeepSplitter) != SuspendFlags::KeepSplitter)
        ImDrawList_SwapSplitter(m_DrawList, m_Splitter);
    auto lastChannel = m_DrawList->_Splitter._Current;
    m_DrawList->ChannelsSetCurrent(m_ExternalChannel);
    if (m_IsCanvasVisible)
        m_Canvas.Resume();
    m_DrawList->ChannelsSetCurrent(lastChannel);
}

bool ed::EditorContext::IsSuspended()
{
    return m_Canvas.IsSuspended();
}

bool ed::EditorContext::IsFocused()
{
    return m_IsFocused;
}

bool ed::EditorContext::IsHovered() const
{
    return m_IsHovered;
}

bool ed::EditorContext::IsHoveredWithoutOverlapp() const
{
    return m_IsHoveredWithoutOverlapp;
}

bool ed::EditorContext::CanAcceptUserInput() const
{
    return m_IsFocused && m_IsHovered;
}

int ed::EditorContext::CountLiveNodes() const
{
    return (int)std::count_if(m_Nodes.begin(),  m_Nodes.end(),  [](const Node* node)  { return node->m_IsLive; });
}

int ed::EditorContext::CountLivePins() const
{
    return (int)std::count_if(m_Pins.begin(),   m_Pins.end(),   [](const Pin*  pin)   { return pin->m_IsLive; });
}

int ed::EditorContext::CountLiveLinks() const
{
    return (int)std::count_if(m_Links.begin(),  m_Links.end(),  [](const Link* link)  { return link->m_IsLive; });
}

ed::Pin* ed::EditorContext::CreatePin(PinId id, PinKind kind)
{
    IM_ASSERT(nullptr == FindObject(id));
    auto pin = new Pin(this, id, kind);
    m_Pins.push_back({id, pin});
    m_PinMap[id.Get()] = pin;
    return pin;
}

ed::Node* ed::EditorContext::CreateNode(NodeId id)
{
    IM_ASSERT(nullptr == FindObject(id));
    auto node = new Node(this, id);
    m_Nodes.push_back({id, node});
    m_NodeMap[id.Get()] = node;
    node->m_IsLive = false;

    return node;
}

ed::Link* ed::EditorContext::CreateLink(LinkId id)
{
    IM_ASSERT(nullptr == FindObject(id));
    auto link = new Link(this, id);
    m_Links.push_back({id, link});
    m_LinkMap[id.Get()] = link;

    return link;
}

ed::Node* ed::EditorContext::FindNode(NodeId id)
{
    auto it = m_NodeMap.find(id.Get());
    return (it != m_NodeMap.end()) ? it->second : nullptr;
}

ed::Pin* ed::EditorContext::FindPin(PinId id)
{
    auto it = m_PinMap.find(id.Get());
    return (it != m_PinMap.end()) ? it->second : nullptr;
}

ed::Link* ed::EditorContext::FindLink(LinkId id)
{
    auto it = m_LinkMap.find(id.Get());
    return (it != m_LinkMap.end()) ? it->second : nullptr;
}

ed::Object* ed::EditorContext::FindObject(ObjectId id)
{
    if (id.IsNodeId())
        return FindNode(id.AsNodeId());
    else if (id.IsLinkId())
        return FindLink(id.AsLinkId());
    else if (id.IsPinId())
        return FindPin(id.AsPinId());
    else
        return nullptr;
}

ed::Node* ed::EditorContext::GetNode(NodeId id)
{
    auto node = FindNode(id);
    if (!node)
        node = CreateNode(id);
    return node;
}

ed::Pin* ed::EditorContext::GetPin(PinId id, PinKind kind)
{
    if (auto pin = FindPin(id))
    {
        pin->m_Kind = kind;
        return pin;
    }
    else
        return CreatePin(id, kind);
}

ed::Link* ed::EditorContext::GetLink(LinkId id)
{
    if (auto link = FindLink(id))
        return link;
    else
        return CreateLink(id);
}

ed::Link* ed::EditorContext::FindLinkAt(const ImVec2& p)
{
    for (auto& link : m_Links)
        if (link->TestHit(p, c_LinkSelectThickness))
            return link;

    return nullptr;
}

ed::Link* ed::EditorContext::FindLinkLabelAt(const ImVec2& p) const
{
    auto search = [&](bool onlySelected) -> Link*
    {
        for (const auto& wrapper : m_Links)
        {
            Link* link = wrapper.m_Object;
            // Only floating labels (not already anchored to an existing waypoint) use FindLinkLabelAt
            if (!link || !link->m_IsLive || !link->m_LabelVisible || link->GetValidLabelWaypointIndex() >= 0)
                continue;
            if (onlySelected && !link->m_IsSelected)
                continue;
            if (!onlySelected && link->m_IsSelected)
                continue;

            ImRect rect = link->m_LabelRect;
            rect.Expand(1.0f);
            if (rect.Contains(p))
                return link;
        }
        return nullptr;
    };

    if (Link* hit = search(true))
        return hit;
    return search(false);
}

ed::WaypointRef ed::EditorContext::FindWaypointAt(const ImVec2& p) const
{
    const float viewScale = m_Canvas.ViewScale();
    const float hitRadius = ImClamp(c_WaypointHitRadius / ImMax(0.35f, viewScale), c_WaypointHitRadius, 16.0f);
    const float hitRadiusSq = hitRadius * hitRadius;

    auto searchLinks = [&](bool onlySelected) -> WaypointRef
    {
        WaypointRef bestDot;
        float bestDistSq = hitRadiusSq;
        WaypointRef bestLabel;
        for (const auto& wrapper : m_Links)
        {
            const Link* link = wrapper.m_Object;
            if (!link || !link->m_IsLive || link->m_Waypoints.empty())
                continue;
            if (onlySelected && !link->m_IsSelected)
                continue;
            if (!onlySelected && link->m_IsSelected)
                continue;

            const int labelWpIdx = link->GetValidLabelWaypointIndex();
            for (size_t i = 0; i < link->m_Waypoints.size(); ++i)
            {
                if (link->m_LabelVisible && static_cast<int>(i) == labelWpIdx)
                    continue;
                const ImVec2 wp(link->m_Waypoints[i].x, link->m_Waypoints[i].y);
                const float dSq = ImLengthSqr(p - wp);
                if (dSq <= bestDistSq)
                {
                    bestDistSq = dSq;
                    bestDot = WaypointRef{ link->m_ID, static_cast<int>(i) };
                }
            }

            if (!bestLabel.IsValid() && link->m_LabelVisible && labelWpIdx >= 0)
            {
                ImRect labelRect = link->m_LabelRect;
                labelRect.Expand(1.0f);
                if (labelRect.Contains(p))
                    bestLabel = WaypointRef{ link->m_ID, labelWpIdx };
            }
        }
        return bestDot.IsValid() ? bestDot : bestLabel;
    };

    WaypointRef hit = searchLinks(true);
    if (hit.IsValid())
        return hit;
    return searchLinks(false);
}

ImU32 ed::EditorContext::GetColor(StyleColor colorIndex) const
{
    return ImColor(m_Style.Colors[colorIndex]);
}

ImU32 ed::EditorContext::GetColor(StyleColor colorIndex, float alpha) const
{
    auto color = m_Style.Colors[colorIndex];
    return ImColor(color.x, color.y, color.z, color.w * alpha);
}

int ed::EditorContext::GetNodeIds(NodeId* nodes, int size) const
{
    if (size <= 0)
        return 0;

    int result = 0;
    for (auto node : m_Nodes)
    {
        if (!node->m_IsLive)
            continue;

        *nodes++ = node->m_ID;
        ++result;
        if (--size == 0)
            break;
    }

    return result;
}

void ed::EditorContext::RegisterAnimation(Animation* animation)
{
    if (!animation || m_LiveAnimationIndices.find(animation) != m_LiveAnimationIndices.end())
        return;

    m_LiveAnimationIndices.emplace(animation, m_LiveAnimations.size());
    m_LiveAnimations.push_back(animation);
}

void ed::EditorContext::UnregisterAnimation(Animation* animation)
{
    auto it = m_LiveAnimationIndices.find(animation);
    if (it == m_LiveAnimationIndices.end())
        return;

    const size_t idx = it->second;
    const size_t lastIdx = m_LiveAnimations.size() - 1;
    if (idx != lastIdx)
    {
        Animation* moved = m_LiveAnimations[lastIdx];
        m_LiveAnimations[idx] = moved;
        m_LiveAnimationIndices[moved] = idx;
    }
    m_LiveAnimations.pop_back();
    m_LiveAnimationIndices.erase(it);
}

void ed::EditorContext::UpdateAnimations()
{
    m_LastLiveAnimations = m_LiveAnimations;

    for (auto animation : m_LastLiveAnimations)
    {
        if (m_LiveAnimationIndices.find(animation) != m_LiveAnimationIndices.end())
            animation->Update();
    }
}

void ed::EditorContext::Flow(Link* link, FlowDirection direction)
{
    m_FlowAnimationController.Flow(link, direction);
}

void ed::EditorContext::SetUserContext(bool globalSpace)
{
    const auto mousePos = ImGui::GetMousePos();

    // Move drawing cursor to mouse location and prepare layer for
    // content added by user.
    if (globalSpace)
        ImGui::SetCursorScreenPos(m_Canvas.FromLocal(mousePos));
    else
        ImGui::SetCursorScreenPos(m_Canvas.FromLocal(mousePos));
        //ImGui::SetCursorScreenPos(ImFloor(mousePos));
        //ImGui::SetCursorScreenPos(ImVec2(floorf(mousePos.x), floorf(mousePos.y)));

    if (!IsSuspended())
    {
        m_DrawList->ChannelsSetCurrent(c_UserChannel_Content);
    }

    // #debug
    // drawList->AddCircleFilled(ImGui::GetMousePos(), 4, IM_COL32(0, 255, 0, 255));
}

void ed::EditorContext::EnableShortcuts(bool enable)
{
    m_ShortcutsEnabled = enable;
}

bool ed::EditorContext::AreShortcutsEnabled()
{
    return m_ShortcutsEnabled;
}

ImDrawList* ed::EditorContext::GetCanvasOverlayDrawList()
{
    if (!m_DrawList || IsSuspended())
        return nullptr;
    if (m_DrawList->_Splitter._Count <= c_UserChannel_CanvasOverlay)
        return nullptr;
    m_DrawList->ChannelsSetCurrent(c_UserChannel_CanvasOverlay);
    return m_DrawList;
}

ax::NodeEditor::PinId ed::EditorContext::GetActiveCreatePin() const
{
    if (!m_CreateItemAction.m_IsActive)
        return PinId::Invalid;
    if (m_CreateItemAction.m_DraggedPin)
        return m_CreateItemAction.m_DraggedPin->m_ID;
    if (m_CreateItemAction.m_LinkStart)
        return m_CreateItemAction.m_LinkStart->m_ID;
    return PinId::Invalid;
}

ed::Control ed::EditorContext::BuildControl(bool allowOffscreen)
{
    m_IsHovered = false;
    m_IsHoveredWithoutOverlapp = false;

    const auto windowHovered = ImGui::IsWindowHovered();
    const auto widgetHovered = ImGui::IsMouseHoveringRect(m_Canvas.ViewRect().Min, m_Canvas.ViewRect().Max, true);

    if (!allowOffscreen && !windowHovered && !widgetHovered)
        return Control();

    const auto mousePos = ImGui::GetMousePos();

    // Expand clip rectangle to always contain cursor
    auto editorRect = m_Canvas.ViewRect();
    auto isMouseOffscreen = allowOffscreen && !editorRect.Contains(mousePos);
    if (isMouseOffscreen)
    {
        // Extend clip rect to capture off-screen mouse cursor
        editorRect.Add(ImFloor(mousePos));
        editorRect.Add(ImVec2(ImCeil(mousePos.x), ImCeil(mousePos.y)));

        ImGui::PushClipRect(editorRect.Min, editorRect.Max, false);
    }

    ImGuiID activeId            = 0;
    Object* hotObject           = nullptr;
    Object* activeObject        = nullptr;
    Object* clickedObject       = nullptr;
    int     clickedButtonIndex  = -1;
    Object* doubleClickedObject = nullptr;

    ImGuiButtonFlags extraFlags = ImGuiButtonFlags_None;
    extraFlags |= ImGuiButtonFlags_MouseButtonLeft;
    extraFlags |= ImGuiButtonFlags_MouseButtonRight;
    extraFlags |= ImGuiButtonFlags_MouseButtonMiddle;

    static auto invisibleButtonEx = [](const char* str_id, const ImVec2& size_arg, ImGuiButtonFlags extraFlags) -> int
    {
        using namespace ImGui;

        ImGuiWindow* window = GetCurrentWindow();
        if (window->SkipItems)
            return -1;

        if (size_arg.x == 0.0f || size_arg.y == 0.0f)
            return false;

        const ImGuiID id = window->GetID(str_id);
        ImVec2 size = CalcItemSize(size_arg, 0.0f, 0.0f);
        const ImRect bb(window->DC.CursorPos, window->DC.CursorPos + size);
        ItemSize(size);
        if (!ItemAdd(bb, id))
            return -1;

        auto buttonIndex = ImGui::GetCurrentContext()->ActiveIdMouseButton;

        bool hovered, held;
        bool pressed = ButtonBehavior(bb, id, &hovered, &held, extraFlags);

        return pressed ? buttonIndex : -1;
    };

    // Emits invisible button and returns true if it is clicked.
    auto emitInteractiveAreaEx = [&activeId](ObjectId id, const ImRect& rect, ImGuiButtonFlags extraFlags) -> int
    {
        char idString[33] = { 0 }; // itoa can output 33 bytes maximum
        snprintf(idString, 32, "%p", id.AsPointer());
        ImGui::SetCursorScreenPos(rect.Min);

        // debug
        //if (id < 0) return ImGui::Button(idString, to_imvec(rect.size));

        auto buttonIndex = invisibleButtonEx(idString, rect.GetSize(), extraFlags);

        // #debug
        //ImGui::GetWindowDrawList()->AddRectFilled(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), IM_COL32(0, 255, 0, 64));

        if (ImGui::IsItemActive())
            activeId = ImGui::GetActiveID();

        return buttonIndex;
    };

    auto emitInteractiveArea = [&emitInteractiveAreaEx, extraFlags](ObjectId id, const ImRect& rect)
    {
        return emitInteractiveAreaEx(id, rect, extraFlags);
    };

    // Check input interactions over area.
    auto checkInteractionsInArea = [this, &emitInteractiveArea, &hotObject, &activeObject, &clickedObject, &clickedButtonIndex, &doubleClickedObject](ObjectId id, const ImRect& rect, Object* object)
    {
        const int buttonIndex = emitInteractiveArea(id, rect);
        if (buttonIndex >= 0)
        {
            clickedObject      = object;
            clickedButtonIndex = buttonIndex;
        }
        if (!doubleClickedObject && ImGui::IsMouseDoubleClicked(m_Config.DragButtonIndex) && ImGui::IsItemHovered())
            doubleClickedObject = object;

        if (!hotObject && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem))
            hotObject = object;

        if (ImGui::IsItemActive())
            activeObject = object;
    };

    // Process live nodes and pins.
    for (auto nodeIt = m_Nodes.rbegin(), nodeItEnd = m_Nodes.rend(); nodeIt != nodeItEnd; ++nodeIt)
    {
        auto node = *nodeIt;

        if (!node->m_IsLive) continue;

        // Check for interactions with live pins in node before
        // processing node itself. Pins does not overlap each other
        // and all are within node bounds.
        for (auto pin = node->m_LastPin; pin; pin = pin->m_PreviousPin)
        {
            if (!pin->m_IsLive) continue;

            checkInteractionsInArea(pin->m_ID, pin->m_Bounds, pin);
        }

        // Check for interactions with node.
        checkInteractionsInArea(node->m_ID, node->m_Bounds, node);
    }

    // Links are not regular widgets and must be done manually since
    // ImGui does not support interactive elements with custom hit maps.
    //
    // Links can steal input from background.

    // Links are just over background. So if anything else
    // is hovered we can skip them.
    WaypointRef hotWaypoint;
    Link* hotLabelLink = nullptr;
    if (nullptr == hotObject)
    {
        hotWaypoint = FindWaypointAt(mousePos);
        if (hotWaypoint.IsValid())
            hotObject = FindLink(hotWaypoint.Link);
        else
        {
            hotLabelLink = FindLinkLabelAt(mousePos);
            if (hotLabelLink)
                hotObject = hotLabelLink;
            else
                hotObject = FindLinkAt(mousePos);
        }
    }

    ImGuiButtonFlags backgroundExtraFlags = ImGuiButtonFlags_None;
    if (m_Config.DragButtonIndex == 0 || m_Config.SelectButtonIndex == 0 || m_Config.NavigateButtonIndex == 0 || m_Config.ContextMenuButtonIndex == 0)
        backgroundExtraFlags |= ImGuiButtonFlags_MouseButtonLeft;
    if (m_Config.DragButtonIndex == 1 || m_Config.SelectButtonIndex == 1 || m_Config.NavigateButtonIndex == 1 || m_Config.ContextMenuButtonIndex == 1)
        backgroundExtraFlags |= ImGuiButtonFlags_MouseButtonRight;
    if (m_Config.DragButtonIndex == 2 || m_Config.SelectButtonIndex == 2 || m_Config.NavigateButtonIndex == 2 || m_Config.ContextMenuButtonIndex == 2)
        backgroundExtraFlags |= ImGuiButtonFlags_MouseButtonMiddle;

    auto isMouseDoubleClickOverBackground = [doubleClickedObject, backgroundExtraFlags]() -> int
    {
        if (doubleClickedObject)
            return -1;

        if (!ImGui::IsItemHovered())
            return -1;

        if ((backgroundExtraFlags & ImGuiButtonFlags_MouseButtonLeft) && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
            return ImGuiButtonFlags_MouseButtonLeft;
        if ((backgroundExtraFlags & ImGuiButtonFlags_MouseButtonRight) && ImGui::IsMouseDoubleClicked(ImGuiButtonFlags_MouseButtonRight))
            return ImGuiButtonFlags_MouseButtonRight;
        if ((backgroundExtraFlags & ImGuiButtonFlags_MouseButtonMiddle) && ImGui::IsMouseDoubleClicked(ImGuiButtonFlags_MouseButtonMiddle))
            return ImGuiButtonFlags_MouseButtonMiddle;

        return -1;
    };

    // Check for interaction with background.
    auto backgroundClickButonIndex        = emitInteractiveAreaEx(NodeId(0), editorRect, backgroundExtraFlags);
    auto backgroundDoubleClickButtonIndex = isMouseDoubleClickOverBackground();
    auto isBackgroundActive               = ImGui::IsItemActive();
    auto isBackgroundHot                  = !hotObject;
    auto isDragging                       = ImGui::IsMouseDragging(0, 1) || ImGui::IsMouseDragging(1, 1) || ImGui::IsMouseDragging(2, 1);

    if (backgroundDoubleClickButtonIndex >= 0)
        backgroundClickButonIndex = -1;

    if (isMouseOffscreen)
        ImGui::PopClipRect();

    // Process link & waypoint input using background interactions.
    auto hotLink = hotObject ? hotObject->AsLink() : nullptr;

    WaypointRef activeWaypoint;
    WaypointRef clickedWaypoint;
    WaypointRef doubleClickedWaypoint;
    Link* activeLabelLink = nullptr;
    ImVec2 doubleClickedLinkPos(0, 0);
    int doubleClickedLinkInsertIndex = -1;

    // Track active waypoint before falling back to active label / link.
    if (!isDragging && isBackgroundActive && hotWaypoint.IsValid() && !m_LastActiveWaypoint.IsValid())
        m_LastActiveWaypoint = hotWaypoint;
    if (isBackgroundActive && m_LastActiveWaypoint.IsValid())
    {
        if (auto* activeWpLink = FindLink(m_LastActiveWaypoint.Link);
            activeWpLink && activeWpLink->m_IsLive &&
            m_LastActiveWaypoint.Index >= 0 &&
            static_cast<size_t>(m_LastActiveWaypoint.Index) < activeWpLink->m_Waypoints.size())
        {
            activeWaypoint     = m_LastActiveWaypoint;
            activeObject       = activeWpLink;
            isBackgroundActive = false;
        }
        else
        {
            m_LastActiveWaypoint = WaypointRef{};
        }
    }
    else if (!isBackgroundActive && m_LastActiveWaypoint.IsValid())
    {
        m_LastActiveWaypoint = WaypointRef{};
    }

    // Track active 0-waypoint link label (for drag-to-create waypoint).
    if (!activeWaypoint.IsValid())
    {
        if (!isDragging && isBackgroundActive && hotLabelLink && !m_LastActiveLabelLink)
            m_LastActiveLabelLink = hotLabelLink;
        if (isBackgroundActive && m_LastActiveLabelLink)
        {
            if (m_LastActiveLabelLink->m_IsLive)
            {
                activeLabelLink    = m_LastActiveLabelLink;
                activeObject       = m_LastActiveLabelLink;
                isBackgroundActive = false;
            }
            else
            {
                m_LastActiveLabelLink = nullptr;
            }
        }
        else if (!isBackgroundActive && m_LastActiveLabelLink)
        {
            m_LastActiveLabelLink = nullptr;
        }
    }

    // ImGui take care of tracking active items. With link
    // we must do this ourself.
    if (!activeWaypoint.IsValid() && !activeLabelLink)
    {
        if (!isDragging && isBackgroundActive && hotLink && !m_LastActiveLink)
            m_LastActiveLink = hotLink;
        if (isBackgroundActive && m_LastActiveLink)
        {
            activeObject       = m_LastActiveLink;
            isBackgroundActive = false;
        }
        else if (!isBackgroundActive && m_LastActiveLink)
            m_LastActiveLink = nullptr;
    }

    // Steal click from background if waypoint or link is hovered.
    if (!isDragging && backgroundClickButonIndex >= 0 && hotWaypoint.IsValid())
    {
        clickedWaypoint           = hotWaypoint;
        clickedObject             = hotLink;
        clickedButtonIndex        = backgroundClickButonIndex;
        backgroundClickButonIndex = -1;
    }
    else if (!isDragging && backgroundClickButonIndex >= 0 && hotLink)
    {
        clickedObject             = hotLink;
        clickedButtonIndex        = backgroundClickButonIndex;
        backgroundClickButonIndex = -1;
    }

    // Steal double-click from background if waypoint or link is hovered (DragButtonIndex only).
    if (!isDragging && backgroundDoubleClickButtonIndex >= 0 &&
        ImGui::IsMouseDoubleClicked(m_Config.DragButtonIndex))
    {
        if (hotWaypoint.IsValid())
        {
            doubleClickedWaypoint            = hotWaypoint;
            backgroundDoubleClickButtonIndex = -1;
        }
        else if (hotLabelLink)
        {
            // Floating label is not yet pinned to a waypoint; consume double-click so it doesn't spawn a dot underneath it.
            backgroundDoubleClickButtonIndex = -1;
        }
        else if (hotLink)
        {
            doubleClickedObject              = hotLink;
            doubleClickedLinkPos             = mousePos;
            doubleClickedLinkInsertIndex     = hotLink->FindInsertIndex(mousePos);
            backgroundDoubleClickButtonIndex = -1;
        }
    }

    if (activeId)
        m_EditorActiveId = activeId;

    if (ImGui::IsAnyItemActive() && ImGui::GetActiveID() != m_EditorActiveId)
        return Control();

    m_IsHovered = ImGui::IsItemHovered(ImGuiHoveredFlags_RectOnly);
    m_IsHoveredWithoutOverlapp = ImGui::IsItemHovered();
    if (!allowOffscreen && !m_IsHovered)
        return Control();

# if IMGUI_VERSION_NUM >= 18836
    if (m_IsHoveredWithoutOverlapp)
        ImGui::SetItemKeyOwner(ImGuiKey_MouseWheelY);
# elif IMGUI_VERSION_NUM >= 17909
    if (m_IsHoveredWithoutOverlapp)
        ImGui::SetItemUsingMouseWheel();
# endif

    return Control(hotObject, activeObject, clickedObject, doubleClickedObject,
        isBackgroundHot, isBackgroundActive, backgroundClickButonIndex, backgroundDoubleClickButtonIndex,
        hotWaypoint, activeWaypoint, clickedWaypoint, doubleClickedWaypoint,
        hotLabelLink, activeLabelLink,
        doubleClickedLinkPos, doubleClickedLinkInsertIndex, clickedButtonIndex);
}

void ed::EditorContext::ShowMetrics(const Control& control)
{
    auto& io = ImGui::GetIO();

    auto getObjectName = [](Object* object)
    {
        if (!object) return "";
        else if (object->AsNode())  return "Node";
        else if (object->AsPin())   return "Pin";
        else if (object->AsLink())  return "Link";
        else return "";
    };

    auto getHotObjectName = [&control, &getObjectName]()
    {
        if (control.HotObject)
            return getObjectName(control.HotObject);
        else if (control.BackgroundHot)
            return "Background";
        else
            return "<unknown>";
    };

    auto getActiveObjectName = [&control, &getObjectName]()
    {
        if (control.ActiveObject)
            return getObjectName(control.ActiveObject);
        else if (control.BackgroundActive)
            return "Background";
        else
            return "<unknown>";
    };

    auto liveNodeCount  = CountLiveNodes();
    auto livePinCount   = CountLivePins();
    auto liveLinkCount  = CountLiveLinks();

    auto canvasRect     = m_Canvas.Rect();
    auto viewRect       = m_Canvas.ViewRect();
    auto localMousePos  = m_Canvas.ToLocal(io.MousePos);
    auto globalMousePos = io.MousePos;

    ImGui::SetCursorScreenPos(canvasRect.Min + ImVec2(5, 5));
    ImGui::BeginGroup();
    ImGui::Text("Is Focused: %s", m_IsFocused ? "true" : "false");
    ImGui::Text("Is Hovered: %s", m_IsHovered ? "true" : "false");
    ImGui::Text("Is Hovered (without overlapp): %s", m_IsHoveredWithoutOverlapp ? "true" : "false");
    ImGui::Text("Accept Input: %s", CanAcceptUserInput() ? "true" : "false");
    ImGui::Text("View Position: { x=%g y=%g }", viewRect.Min.x, viewRect.Min.y);
    ImGui::Text("View Size: { w=%g h=%g }", viewRect.GetWidth(), viewRect.GetHeight());
    ImGui::Text("Canvas Size: { w=%g h=%g }", canvasRect.GetWidth(), canvasRect.GetHeight());
    ImGui::Text("Mouse: { x=%.0f y=%.0f } global: { x=%g y=%g }", localMousePos.x, localMousePos.y, globalMousePos.x, globalMousePos.y);
    ImGui::Text("Live Nodes: %d", liveNodeCount);
    ImGui::Text("Live Pins: %d", livePinCount);
    ImGui::Text("Live Links: %d", liveLinkCount);
    ImGui::Text("Hot Object: %s (%p)", getHotObjectName(), control.HotObject ? control.HotObject->ID().AsPointer() : nullptr);
    if (auto node = control.HotObject ? control.HotObject->AsNode() : nullptr)
    {
        ImGui::SameLine();
        ImGui::Text("{ x=%g y=%g w=%g h=%g }", node->m_Bounds.Min.x, node->m_Bounds.Min.y, node->m_Bounds.GetWidth(), node->m_Bounds.GetHeight());
    }
    ImGui::Text("Active Object: %s (%p)", getActiveObjectName(), control.ActiveObject ? control.ActiveObject->ID().AsPointer() : nullptr);
    if (auto node = control.ActiveObject ? control.ActiveObject->AsNode() : nullptr)
    {
        ImGui::SameLine();
        ImGui::Text("{ x=%g y=%g w=%g h=%g }", node->m_Bounds.Min.x, node->m_Bounds.Min.y, node->m_Bounds.GetWidth(), node->m_Bounds.GetHeight());
    }
    ImGui::Text("Action: %s", m_CurrentAction ? m_CurrentAction->GetName() : "<none>");
    ImGui::Text("Action Is Dragging: %s", m_CurrentAction && m_CurrentAction->IsDragging() ? "Yes" : "No");
    m_NavigateAction.ShowMetrics();
    m_DragAction.ShowMetrics();
    m_SelectAction.ShowMetrics();
    m_ContextMenuAction.ShowMetrics();
    m_CreateItemAction.ShowMetrics();
    m_DeleteItemsAction.ShowMetrics();
    ImGui::EndGroup();
}




//------------------------------------------------------------------------------
//
// Animation
//
//------------------------------------------------------------------------------
ed::Animation::Animation(EditorContext* editor):
    Editor(editor),
    m_State(Stopped),
    m_Time(0.0f),
    m_Duration(0.0f)
{
}

ed::Animation::~Animation()
{
    Stop();
}

void ed::Animation::Play(float duration)
{
    if (IsPlaying())
        Stop();

    m_State = Playing;
    if (duration < 0)
        duration = 0.0f;

    m_Time     = 0.0f;
    m_Duration = duration;

    OnPlay();

    Editor->RegisterAnimation(this);

    if (duration == 0.0f)
        Finish();
}

void ed::Animation::Stop()
{
    if (!IsPlaying())
        return;

    m_State = Stopped;

    Editor->UnregisterAnimation(this);

    OnStop();
}

void ed::Animation::Finish()
{
    if (!IsPlaying())
        return;

    OnFinish();

    Stop();
}

void ed::Animation::Update()
{
    if (!IsPlaying())
        return;

    m_Time += ImMax(0.0f, ImGui::GetIO().DeltaTime);
    if (m_Time < m_Duration)
    {
        const float progress = GetProgress();
        OnUpdate(progress);
    }
    else
    {
        OnFinish();
        Stop();
    }
}




//------------------------------------------------------------------------------
//
// Navigate Animation
//
//------------------------------------------------------------------------------
ed::NavigateAnimation::NavigateAnimation(EditorContext* editor, NavigateAction& scrollAction):
    Animation(editor),
    Action(scrollAction)
{
}

void ed::NavigateAnimation::NavigateTo(const ImRect& target, float duration)
{
    Stop();

    m_Start      = Action.GetViewRect();
    m_Target     = target;

    // Skip tiny animations
    auto minoffset = m_Target.Min - m_Start.Min;
    auto maxOffset = m_Target.Max - m_Start.Max;
    auto epsilon   = 1e-4f;
    if (ImFabs(minoffset.x) < epsilon && ImFabs(minoffset.y) < epsilon &&
        ImFabs(maxOffset.x) < epsilon && ImFabs(maxOffset.y) < epsilon)
    {
        duration = 0;
    }

    Play(duration);
}

void ed::NavigateAnimation::OnUpdate(float progress)
{
    ImRect current;
    current.Min = ImEasing::EaseOutQuad(m_Start.Min, m_Target.Min - m_Start.Min, progress);
    current.Max = ImEasing::EaseOutQuad(m_Start.Max, m_Target.Max - m_Start.Max, progress);
    Action.SetViewRect(current);
}

void ed::NavigateAnimation::OnStop()
{
}

void ed::NavigateAnimation::OnFinish()
{
    Action.SetViewRect(m_Target);
}




//------------------------------------------------------------------------------
//
// Flow Animation
//
//------------------------------------------------------------------------------
ed::FlowAnimation::FlowAnimation(FlowAnimationController* controller):
    Animation(controller->Editor),
    Controller(controller),
    m_Link(nullptr),
    m_LinkId(LinkId::Invalid),
    m_Speed(0.0f),
    m_MarkerDistance(30.0f),
    m_Offset(0.0f),
    m_InFreePool(false)
{
}

void ed::FlowAnimation::Flow(ed::Link* link, float markerDistance, float speed, float duration)
{
    // If restarting an already-active flow on the same link, unregister cleanly without
    // triggering OnStop() -> Controller->Release() (which would pool this active instance).
    if (IsPlaying())
    {
        m_State = Stopped;
        Editor->UnregisterAnimation(this);
    }

    if (m_Link != link)
        m_Offset = 0.0f;

    m_MarkerDistance = markerDistance;
    m_Speed          = speed;
    m_Link           = link;
    m_LinkId         = link ? link->m_ID : LinkId::Invalid;

    Play(duration);
}

void ed::FlowAnimation::Draw(ImDrawList* drawList, const wire_geom::FlowLodParams& lod, size_t& outGlowDraws, size_t& outMarkerDraws)
{
    if (!IsPlaying() || !IsLinkValid() || !m_Link->IsVisible())
        return;

    if (lod.mode == wire_geom::FlowLodMode::Skip)
        return;

    const auto progress  = GetProgress();
    const auto flowAlpha = 1.0f - progress * progress;
    const auto flowColor = Editor->GetColor(StyleColor_Flow, flowAlpha);

    m_Link->Draw(drawList, flowColor, 2.0f);
    ++outGlowDraws;

    if (lod.mode == wire_geom::FlowLodMode::WireOnly)
        return;

    const auto& poly = m_Link->m_Path.polyline;
    const auto& cum  = m_Link->m_Path.cumulativeLengths;
    const float pathLength = m_Link->m_Path.totalLength;
    if (poly.size() < 2 || poly.size() != cum.size() || pathLength <= 0.0f)
        return;

    const float effectiveDistance = lod.effectiveMarkerDistance;
    if (effectiveDistance <= 1e-3f)
        return;

    float offset = fmodf(m_Offset, effectiveDistance);
    if (offset < 0.0f)
        offset += effectiveDistance;

    const auto markerAlpha  = powf(1.0f - progress, 0.35f);
    const auto markerRadius = 4.0f * (1.0f - progress) + 2.0f;
    const auto markerColor  = Editor->GetColor(StyleColor_FlowMarker, markerAlpha);
    const int  numSegments  = lod.markerSegments;

    // O(M) single monotonic cursor walk along m_Link->m_Path (zero copy, no per-marker search)
    size_t cursor = 1;
    const size_t pathCount = poly.size();
    for (float d = offset; d < pathLength; d += effectiveDistance)
    {
        while (cursor + 1 < pathCount && cum[cursor] < d)
            ++cursor;

        const float d0 = cum[cursor - 1];
        const float d1 = cum[cursor];
        const float segLen = d1 - d0;
        const float t = (segLen > 1e-6f) ? ImClamp((d - d0) / segLen, 0.0f, 1.0f) : 0.0f;
        const Vec2& p0 = poly[cursor - 1];
        const Vec2& p1 = poly[cursor];
        const ImVec2 pos(p0.x + (p1.x - p0.x) * t, p0.y + (p1.y - p0.y) * t);
        drawList->AddCircleFilled(pos, markerRadius, markerColor, numSegments);
        ++outMarkerDraws;
    }
}

bool ed::FlowAnimation::IsLinkValid() const
{
    return m_Link && m_Link->m_IsLive;
}

void ed::FlowAnimation::OnUpdate(float progress)
{
    IM_UNUSED(progress);

    m_Offset += m_Speed * ImGui::GetIO().DeltaTime;
}

void ed::FlowAnimation::OnStop()
{
    Controller->Release(this);
}




//------------------------------------------------------------------------------
//
// Flow Animation Controller
//
//------------------------------------------------------------------------------
ed::FlowAnimationController::FlowAnimationController(EditorContext* editor):
    AnimationController(editor)
{
}

ed::FlowAnimationController::~FlowAnimationController()
{
    vector<FlowAnimation*> active;
    vector<FlowAnimation*> pooled;
    active.swap(m_ActiveAnimations);
    pooled.swap(m_FreePool);
    m_ActiveByLinkId.clear();

    for (auto animation : active)
        delete animation;
    for (auto animation : pooled)
        delete animation;
}

void ed::FlowAnimationController::Flow(Link* link, FlowDirection direction)
{
    if (!link || !link->m_IsLive)
        return;

    auto& editorStyle = Editor->GetStyle();

    auto animation = GetOrCreate(link);

    float speedDirection = 1.0f;
    if (direction == FlowDirection::Backward)
        speedDirection = -1.0f;

    animation->Flow(link, editorStyle.FlowMarkerDistance, editorStyle.FlowSpeed * speedDirection, editorStyle.FlowDuration);
}

void ed::FlowAnimationController::StopForLink(Link* link)
{
    if (!link)
        return;

    auto it = m_ActiveByLinkId.find(link->m_ID.Get());
    if (it == m_ActiveByLinkId.end())
        return;

    FlowAnimation* animation = m_ActiveAnimations[it->second];
    if (animation)
    {
        if (animation->IsPlaying())
            animation->Stop(); // triggers OnStop() -> Release(animation)
        else
            Release(animation);
    }
}

void ed::FlowAnimationController::StopAll()
{
    vector<FlowAnimation*> activeCopy = m_ActiveAnimations;
    for (auto animation : activeCopy)
    {
        if (!animation)
            continue;
        if (animation->IsPlaying())
            animation->Stop();
        else
            Release(animation);
    }
}

void ed::FlowAnimationController::Draw(ImDrawList* drawList)
{
    m_LastFrameGlowDraws      = 0;
    m_LastFrameMarkerDraws    = 0;
    m_LastFrameMarkerSegments = 0;

    if (m_ActiveAnimations.empty())
        return;

    const float zoom = Editor->GetCanvas().ViewScale();
    const wire_geom::FlowLodParams lod =
        wire_geom::computeFlowLodParams(zoom, Editor->GetStyle().FlowMarkerDistance);
    if (lod.mode == wire_geom::FlowLodMode::Skip)
        return;

    m_LastFrameMarkerSegments = lod.markerSegments;
    drawList->ChannelsSetCurrent(c_LinkChannel_Flow);

    for (auto animation : m_ActiveAnimations)
        animation->Draw(drawList, lod, m_LastFrameGlowDraws, m_LastFrameMarkerDraws);
}

ed::FlowAnimation* ed::FlowAnimationController::GetOrCreate(Link* link)
{
    const uintptr_t key = link->m_ID.Get();
    if (auto it = m_ActiveByLinkId.find(key); it != m_ActiveByLinkId.end())
        return m_ActiveAnimations[it->second];

    FlowAnimation* animation = nullptr;
    if (!m_FreePool.empty())
    {
        animation = m_FreePool.back();
        m_FreePool.pop_back();
        animation->m_InFreePool = false;
    }
    else
    {
        animation = new FlowAnimation(this);
    }

    animation->m_LinkId = link->m_ID;
    m_ActiveByLinkId.emplace(key, m_ActiveAnimations.size());
    m_ActiveAnimations.push_back(animation);

    return animation;
}

void ed::FlowAnimationController::Release(FlowAnimation* animation)
{
    if (!animation)
        return;

    const uintptr_t key = animation->m_LinkId.Get();
    if (auto it = m_ActiveByLinkId.find(key); it != m_ActiveByLinkId.end())
    {
        const size_t idx = it->second;
        if (idx < m_ActiveAnimations.size() && m_ActiveAnimations[idx] == animation)
        {
            const size_t lastIdx = m_ActiveAnimations.size() - 1;
            if (idx != lastIdx)
            {
                FlowAnimation* moved = m_ActiveAnimations[lastIdx];
                m_ActiveAnimations[idx] = moved;
                m_ActiveByLinkId[moved->m_LinkId.Get()] = idx;
            }
            m_ActiveAnimations.pop_back();
        }
        m_ActiveByLinkId.erase(it);
    }

    animation->m_Link   = nullptr;
    animation->m_LinkId = LinkId::Invalid;
    animation->m_Offset = 0.0f;

    if (!animation->m_InFreePool)
    {
        animation->m_InFreePool = true;
        m_FreePool.push_back(animation);
    }
}



//------------------------------------------------------------------------------
//
// Navigate Action
//
//------------------------------------------------------------------------------
const float ed::NavigateAction::s_DefaultZoomLevels[] =
{
    0.04f, 0.05f, 0.065f, 0.08f, 0.1f, 0.125f, 0.15f, 0.20f, 0.25f, 0.33f, 0.5f, 0.75f, 1.0f, 1.25f, 1.50f, 2.0f, 2.5f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f
};

const int ed::NavigateAction::s_DefaultZoomLevelCount = sizeof(s_DefaultZoomLevels) / sizeof(*s_DefaultZoomLevels);

ed::NavigateAction::NavigateAction(EditorContext* editor, ImGuiEx::Canvas& canvas):
    EditorAction(editor),
    m_IsActive(false),
    m_Zoom(1),
    m_VisibleRect(),
    m_Scroll(0, 0),
    m_ScrollStart(0, 0),
    m_ScrollDelta(0, 0),
    m_Canvas(canvas),
    m_WindowScreenPos(0, 0),
    m_WindowScreenSize(0, 0),
    m_Animation(editor, *this),
    m_Reason(NavigationReason::Unknown),
    m_LastSelectionId(0),
    m_LastObject(nullptr),
    m_MovingOverEdge(false),
    m_MoveScreenOffset(0, 0),
    m_ZoomLevels(editor->GetConfig().CustomZoomLevels.Size > 0 ? editor->GetConfig().CustomZoomLevels.Data : s_DefaultZoomLevels),
    m_ZoomLevelCount(editor->GetConfig().CustomZoomLevels.Size > 0 ? editor->GetConfig().CustomZoomLevels.Size : s_DefaultZoomLevelCount)
{
}

ed::EditorAction::AcceptResult ed::NavigateAction::Accept(const Control& control)
{
    IM_ASSERT(!m_IsActive);

    if (m_IsActive)
        return False;

    int navBtn = Editor->GetConfig().NavigateButtonIndex;
    if (Editor->CanAcceptUserInput() /*&& !ImGui::IsAnyItemActive()*/ && ImGui::IsMouseDragging(navBtn, 0.0f))
    {
        m_IsActive    = true;
        m_ScrollStart = m_Scroll;
        ImVec2 screenMouse = m_Canvas.GetScreenMousePos();
        ImVec2 screenClick = m_Canvas.GetScreenMouseClickedPos(navBtn);
        ImVec2 screenDelta = (ImGui::IsMousePosValid(&screenMouse) && ImGui::IsMousePosValid(&screenClick))
            ? (screenMouse - screenClick) : ImVec2(0.0f, 0.0f);
        m_ScrollDelta = screenDelta * (m_Zoom != 0.0f ? (1.0f / m_Zoom) : 1.0f);
        m_Scroll      = m_ScrollStart - screenDelta;
    }

    auto& io = ImGui::GetIO();

    if (!Editor->GetConfig().DisableInternalFitView && Editor->CanAcceptUserInput() && ImGui::IsKeyPressed(GetKeyIndexForF()) && Editor->AreShortcutsEnabled())
    {
        const auto zoomMode = io.KeyShift ? NavigateAction::ZoomMode::WithMargin : NavigateAction::ZoomMode::None;

        auto findHotObjectToZoom = [&control]() -> Object*
        {
            if (control.HotObject)
            {
                if (auto pin = control.HotObject->AsPin())
                    return pin->m_Node;
                else
                    return control.HotObject;
            }

            return nullptr;
        };

        bool navigateToContent = false;
        if (!Editor->GetSelectedObjects().empty())
        {
            if (m_Reason != NavigationReason::Selection || m_LastSelectionId != Editor->GetSelectionId() || (zoomMode != NavigateAction::ZoomMode::None))
            {
                m_LastSelectionId = Editor->GetSelectionId();
                NavigateTo(Editor->GetSelectionBounds(), zoomMode, -1.0f, NavigationReason::Selection);
            }
            else
                navigateToContent = true;
        }
        else if(auto hotObject = findHotObjectToZoom())
        {
            if (m_Reason != NavigationReason::Object || m_LastObject != hotObject || (zoomMode != NavigateAction::ZoomMode::None))
            {
                m_LastObject = hotObject;
                auto bounds = hotObject->GetBounds();
                NavigateTo(bounds, zoomMode, -1.0f, NavigationReason::Object);
            }
            else
                navigateToContent = true;
        }
        else
            navigateToContent = true;

        if (navigateToContent)
            NavigateTo(Editor->GetContentBounds(), NavigateAction::ZoomMode::WithMargin, -1.0f, NavigationReason::Content);
    }

    auto visibleRect = GetViewRect();
    if (m_VisibleRect.Min != visibleRect.Min || m_VisibleRect.Max != visibleRect.Max)
    {
        m_VisibleRect = visibleRect;
    }

    // // #debug
    // if (m_DrawList)
    //     m_DrawList->AddCircleFilled(io.MousePos, 4.0f, IM_COL32(255, 0, 255, 255));

    if (HandleZoom(control))
        return True;

    return m_IsActive ? True : False;
}

bool ed::NavigateAction::Process(const Control& control)
{
    IM_UNUSED(control);

    if (!m_IsActive)
        return false;

    int navBtn = Editor->GetConfig().NavigateButtonIndex;
    if (ImGui::IsMouseDragging(navBtn, 0.0f))
    {
        ImVec2 screenMouse = m_Canvas.GetScreenMousePos();
        ImVec2 screenClick = m_Canvas.GetScreenMouseClickedPos(navBtn);
        ImVec2 screenDelta = (ImGui::IsMousePosValid(&screenMouse) && ImGui::IsMousePosValid(&screenClick))
            ? (screenMouse - screenClick) : ImVec2(0.0f, 0.0f);
        m_ScrollDelta = screenDelta * (m_Zoom != 0.0f ? (1.0f / m_Zoom) : 1.0f);
        m_Scroll      = m_ScrollStart - screenDelta;
        m_VisibleRect = GetViewRect();
//         if (IsActive && Animation.IsPlaying())
//             Animation.Target = Animation.Target - ScrollDelta * Animation.TargetZoom;
    }
    else
    {
        m_IsActive = false;
    }

    // #TODO: Handle zoom while scrolling
    // HandleZoom(control);

    return m_IsActive;
}

bool ed::NavigateAction::HandleZoom(const Control& control)
{
    IM_UNUSED(control);

    const auto currentAction  = Editor->GetCurrentAction();
    const auto allowOffscreen = currentAction && currentAction->IsDragging();

    auto& io = ImGui::GetIO();

    if (!io.MouseWheel || (!allowOffscreen && !Editor->IsHoveredWithoutOverlapp()))// && !ImGui::IsAnyItemActive())
        return false;

    auto savedScroll = m_Scroll;
    auto savedZoom   = m_Zoom;

    m_Animation.Finish();

    auto mousePos = io.MousePos;
    auto newZoom  = GetNextZoom(io.MouseWheel);

    auto oldView   = GetView();
    m_Zoom = newZoom;
    auto newView   = GetView();

    auto screenPos = m_Canvas.FromLocal(mousePos, oldView);
    auto canvasPos = m_Canvas.ToLocal(screenPos, newView);

    auto offset       = (canvasPos - mousePos) * m_Zoom;
    auto targetScroll = m_Scroll - offset;

    auto visibleRect = GetViewRect();

    if (m_Scroll != savedScroll || m_Zoom != savedZoom || m_VisibleRect.Min != visibleRect.Min || m_VisibleRect.Max != visibleRect.Max)
    {
        m_Scroll      = savedScroll;
        m_Zoom        = savedZoom;
        m_VisibleRect = visibleRect;
    }

    auto targetRect = m_Canvas.CalcViewRect(ImGuiEx::CanvasView(-targetScroll, newZoom));

    NavigateTo(targetRect, c_MouseZoomDuration, NavigationReason::MouseZoom);

    return true;
}

void ed::NavigateAction::ShowMetrics()
{
    EditorAction::ShowMetrics();

    ImGui::Text("%s:", GetName());
    ImGui::Text("    Active: %s", m_IsActive ? "yes" : "no");
    ImGui::Text("    Scroll: { x=%g y=%g }", m_Scroll.x, m_Scroll.y);
    ImGui::Text("    Zoom: %g", m_Zoom);
    ImGui::Text("    Visible Rect: { l=%g t=%g, r=%g b=%g w=%g h=%g }",
        m_VisibleRect.Min.x, m_VisibleRect.Min.y,
        m_VisibleRect.Max.x, m_VisibleRect.Max.y,
        m_VisibleRect.Max.x - m_VisibleRect.Min.x,
        m_VisibleRect.Max.y - m_VisibleRect.Min.y);
}

void ed::NavigateAction::NavigateTo(const ImRect& bounds, ZoomMode zoomMode, float duration, NavigationReason reason)
{
    if (ImRect_IsEmpty(bounds))
        return;

    if (duration < 0.0f)
        duration = GetStyle().ScrollDuration;

    if (zoomMode == ZoomMode::None)
    {
        auto viewRect       = m_Canvas.ViewRect();
        auto viewRectCenter = viewRect.GetCenter();
        auto targetCenter   = bounds.GetCenter();

        viewRect.Translate(targetCenter - viewRectCenter);

        NavigateTo(viewRect, duration, reason);
    }
    else
    {
        // Grow rect by 5% to leave some reasonable margin
        // from the edges of the canvas.
        auto rect   = bounds;

        if (zoomMode == ZoomMode::WithMargin)
        {
            auto extend = ImMax(rect.GetWidth(), rect.GetHeight());
            rect.Expand(extend * c_NavigationZoomMargin * 0.5f);
        }

        NavigateTo(rect, duration, reason);
    }
}

void ed::NavigateAction::NavigateTo(const ImRect& target, float duration, NavigationReason reason)
{
    m_Reason = reason;

    m_Animation.NavigateTo(target, duration);
}

void ed::NavigateAction::StopNavigation()
{
    m_Animation.Stop();
}

void ed::NavigateAction::FinishNavigation()
{
    m_Animation.Finish();
}

bool ed::NavigateAction::MoveOverEdge(const ImVec2& canvasSize)
{
    // Don't interrupt non-edge animations
    if (m_Animation.IsPlaying())
        return false;

    auto& io = ImGui::GetIO();

    const auto screenMousePos   = io.MousePos;
    const auto screenRect       = ImRect(ImGui::GetCursorScreenPos(), ImGui::GetCursorScreenPos() + canvasSize);

    // Mouse is over screen, do nothing
    if (screenRect.Contains(screenMousePos))
        return false;

    // Several backend move mouse position to -FLT_MAX to indicate
    // uninitialized/unknown state. To prevent all sorts
    // of math problems, we just ignore such state.
    if (screenMousePos.x <= -FLT_MAX || screenMousePos.y <= -FLT_MAX)
        return false;

    const auto minDistance       = ImVec2(-c_MaxMoveOverEdgeDistance, -c_MaxMoveOverEdgeDistance);
    const auto maxDistance       = ImVec2( c_MaxMoveOverEdgeDistance,  c_MaxMoveOverEdgeDistance);

    const auto screenPointOnEdge  = ImRect_ClosestPoint(screenRect, screenMousePos, true);
    const auto offset             = ImMin(ImMax(screenPointOnEdge - screenMousePos, minDistance), maxDistance);
    const auto relativeOffset     = -offset * io.DeltaTime * c_MaxMoveOverEdgeSpeed;

    m_Scroll = m_Scroll + relativeOffset;

    m_MoveScreenOffset  = relativeOffset;
    m_MovingOverEdge    = true;

    return true;
}

void ed::NavigateAction::StopMoveOverEdge()
{
    if (m_MovingOverEdge)
    {
        m_MoveScreenOffset  = ImVec2(0, 0);
        m_MovingOverEdge    = false;
    }
}

void ed::NavigateAction::SetWindow(ImVec2 position, ImVec2 size)
{
    m_WindowScreenPos  = position;
    m_WindowScreenSize = size;
}

ImGuiEx::CanvasView ed::NavigateAction::GetView() const
{
    return ImGuiEx::CanvasView(-m_Scroll, m_Zoom);
}

ImVec2 ed::NavigateAction::GetViewOrigin() const
{
    return -m_Scroll;
}

float ed::NavigateAction::GetViewScale() const
{
    return m_Zoom;
}

void ed::NavigateAction::SetViewRect(const ImRect& rect)
{
    auto view = m_Canvas.CalcCenterView(rect);
    m_Scroll = -view.Origin;
    m_Zoom   =  view.Scale;
}

ImRect ed::NavigateAction::GetViewRect() const
{
    return m_Canvas.CalcViewRect(GetView());
}

float ed::NavigateAction::GetNextZoom(float steps)
{
    if (this->Editor->GetConfig().EnableSmoothZoom)
    {
        return MatchSmoothZoom(steps);
    }
    else
    {
        auto fixedSteps = (int)steps;
        return MatchZoom(fixedSteps, m_ZoomLevels[fixedSteps < 0 ? 0 : m_ZoomLevelCount - 1]);
    }
}

float ed::NavigateAction::MatchSmoothZoom(float steps)
{
    const auto power = Editor->GetConfig().SmoothZoomPower;

    const auto newZoom = m_Zoom * powf(power, steps);
    const float minZoom = (steps < 0.0f && m_Zoom < m_ZoomLevels[0]) ? m_Zoom : m_ZoomLevels[0];
    const float maxZoom = (steps > 0.0f && m_Zoom > m_ZoomLevels[m_ZoomLevelCount - 1]) ? m_Zoom : m_ZoomLevels[m_ZoomLevelCount - 1];
    if (newZoom < minZoom)
        return minZoom;
    else if (newZoom > maxZoom)
        return maxZoom;
    else
        return newZoom;
}

float ed::NavigateAction::MatchZoom(int steps, float fallbackZoom)
{
    if (m_ZoomLevelCount <= 0)
        return fallbackZoom;

    if (steps < 0 && m_Zoom < m_ZoomLevels[0] - 0.001f)
        return m_Zoom;
    if (steps > 0 && m_Zoom > m_ZoomLevels[m_ZoomLevelCount - 1] + 0.001f)
        return m_Zoom;

    auto currentZoomIndex = MatchZoomIndex(steps);
    if (currentZoomIndex < 0)
        return fallbackZoom;

    auto currentZoom = m_ZoomLevels[currentZoomIndex];
    if (fabsf(currentZoom - m_Zoom) > 0.001f)
        return currentZoom;

    auto newIndex = currentZoomIndex + steps;
    if (newIndex >= 0 && newIndex < m_ZoomLevelCount)
        return m_ZoomLevels[newIndex];
    else
        return fallbackZoom;
}

int ed::NavigateAction::MatchZoomIndex(int direction)
{
    int   bestIndex    = -1;
    float bestDistance = 0.0f;

    for (int i = 0; i < m_ZoomLevelCount; ++i)
    {
        auto distance = fabsf(m_ZoomLevels[i] - m_Zoom);
        if (distance < bestDistance || bestIndex < 0)
        {
            bestDistance = distance;
            bestIndex    = i;
        }
    }

    if (bestDistance > 0.001f)
    {
        if (direction > 0)
        {
            ++bestIndex;

            if (bestIndex >= m_ZoomLevelCount)
                bestIndex = m_ZoomLevelCount - 1;
        }
        else if (direction < 0)
        {
            --bestIndex;

            if (bestIndex < 0)
                bestIndex = 0;
        }
    }

    return bestIndex;
}




//------------------------------------------------------------------------------
//
// Drag Action
//
//------------------------------------------------------------------------------
ed::DragAction::DragAction(EditorContext* editor):
    EditorAction(editor),
    m_IsActive(false),
    m_Clear(false),
    m_DraggedObject(nullptr),
    m_FrameDragFinished(false),
    m_IsDraggingWaypoint(false),
    m_IsDraggingNewWaypoint(false),
    m_NewWaypointOriginalCount(0),
    m_DraggedWaypoint(),
    m_WaypointDragStart(0, 0),
    m_WaypointDragCurrent(0, 0),
    m_HasFrameDraggedWaypoint(false),
    m_FrameWaypointDragFinished(false),
    m_FrameDraggedWaypoint()
{
}

void ed::DragAction::ClearFrameDragState()
{
    m_FrameDraggedNodes.clear();
    m_FrameDragFinished = false;
    m_HasFrameDraggedWaypoint = false;
    m_FrameWaypointDragFinished = false;
    m_FrameDraggedWaypoint = DraggedWaypoint{};
}

void ed::DragAction::Reset()
{
    m_IsActive = false;
    m_Clear = false;
    m_DraggedObject = nullptr;
    m_Objects.clear();
    m_FrameDraggedNodes.clear();
    m_FrameDragFinished = false;
    m_IsDraggingWaypoint = false;
    m_IsDraggingNewWaypoint = false;
    m_NewWaypointOriginalCount = 0;
    m_DraggedWaypoint = WaypointRef{};
    m_WaypointDragStart = ImVec2(0, 0);
    m_WaypointDragCurrent = ImVec2(0, 0);
    m_HasFrameDraggedWaypoint = false;
    m_FrameWaypointDragFinished = false;
    m_FrameDraggedWaypoint = DraggedWaypoint{};
}

int ed::DragAction::QueryDraggedNodes(DraggedNode* outNodes, int maxCount, bool* outFinished) const
{
    if (outFinished)
        *outFinished = m_FrameDragFinished;

    const int count = static_cast<int>(m_FrameDraggedNodes.size());
    if (outNodes != nullptr)
    {
        const int toCopy = (maxCount < count) ? (maxCount > 0 ? maxCount : 0) : count;
        for (int i = 0; i < toCopy; ++i)
            outNodes[i] = m_FrameDraggedNodes[static_cast<size_t>(i)];
        return toCopy;
    }
    return count;
}

bool ed::DragAction::QueryDraggedWaypoint(DraggedWaypoint* outWaypoint, bool* outFinished) const
{
    if (outFinished)
        *outFinished = m_FrameWaypointDragFinished;

    if (!m_HasFrameDraggedWaypoint)
        return false;

    if (outWaypoint)
        *outWaypoint = m_FrameDraggedWaypoint;
    return true;
}

ed::EditorAction::AcceptResult ed::DragAction::Accept(const Control& control)
{
    IM_ASSERT(!m_IsActive);

    if (m_IsActive)
        return False;

    if (Editor->CanAcceptUserInput() && control.ActiveWaypoint.IsValid() &&
        ImGui::IsMouseDragging(Editor->GetConfig().DragButtonIndex, 1))
    {
        auto* link = Editor->FindLink(control.ActiveWaypoint.Link);
        if (link && link->m_IsLive &&
            control.ActiveWaypoint.Index >= 0 &&
            static_cast<size_t>(control.ActiveWaypoint.Index) < link->m_Waypoints.size())
        {
            m_IsDraggingWaypoint    = true;
            m_IsDraggingNewWaypoint = false;
            m_DraggedWaypoint       = control.ActiveWaypoint;
            m_DraggedObject         = link;
            const Vec2& startWp     = link->m_Waypoints[static_cast<size_t>(control.ActiveWaypoint.Index)];
            m_WaypointDragStart     = ImVec2(startWp.x, startWp.y);
            m_WaypointDragCurrent   = m_WaypointDragStart;
            m_Objects.resize(0);
            if (!Editor->IsSelected(link))
                Editor->SetSelectedObject(link);
            Editor->SelectWaypoint(link->m_ID, control.ActiveWaypoint.Index);
            m_IsActive = true;
            return True;
        }
    }

    if (Editor->CanAcceptUserInput() && control.ActiveLabelLink &&
        control.ActiveLabelLink->m_IsLive &&
        control.ActiveLabelLink->GetValidLabelWaypointIndex() < 0 &&
        ImGui::IsMouseDragging(Editor->GetConfig().DragButtonIndex, 1))
    {
        auto* link = control.ActiveLabelLink;
        const size_t origCount     = link->m_Waypoints.size();
        const size_t insertIdx     = (link->m_LabelAnchor.waypointSpan <= origCount)
            ? link->m_LabelAnchor.waypointSpan
            : origCount;
        m_IsDraggingWaypoint       = true;
        m_IsDraggingNewWaypoint    = true;
        m_NewWaypointOriginalCount = origCount;
        m_DraggedWaypoint          = WaypointRef{ link->m_ID, static_cast<int>(insertIdx) };
        m_DraggedObject            = link;
        m_WaypointDragStart        = ImVec2(link->m_LabelAnchor.position.x, link->m_LabelAnchor.position.y);
        auto initOffset            = Editor->GetMouseDragDelta(Editor->GetConfig().DragButtonIndex, 0.0f);
        m_WaypointDragCurrent      = Editor->AlignPointToGrid(m_WaypointDragStart + initOffset);
        m_Objects.resize(0);
        if (!Editor->IsSelected(link))
            Editor->SetSelectedObject(link);
        m_IsActive = true;
        return True;
    }

    if (Editor->CanAcceptUserInput() && control.ActiveObject && ImGui::IsMouseDragging(Editor->GetConfig().DragButtonIndex, 1))
    {
        if (!control.ActiveObject->AcceptDrag())
            return False;

        m_IsDraggingWaypoint = false;
        m_IsDraggingNewWaypoint = false;
        m_NewWaypointOriginalCount = 0;
        m_DraggedWaypoint = WaypointRef{};
        m_DraggedObject = control.ActiveObject;

        m_Objects.resize(0);
        m_Objects.push_back(m_DraggedObject);

        if (Editor->IsSelected(m_DraggedObject))
        {
            for (auto selectedObject : Editor->GetSelectedObjects())
                if (auto selectedNode = selectedObject->AsNode())
                    if (selectedNode != m_DraggedObject && selectedNode->AcceptDrag())
                        m_Objects.push_back(selectedNode);
        }

        m_IsActive = true;
    }

    return m_IsActive ? True : False;
}

bool ed::DragAction::Process(const Control& control)
{
    if (m_Clear)
    {
        m_Clear = false;
        return false;
    }

    if (!m_IsActive)
        return false;

    if (m_IsDraggingWaypoint)
    {
        const bool stillActive = m_IsDraggingNewWaypoint
            ? (control.ActiveLabelLink == m_DraggedObject)
            : (control.ActiveWaypoint == m_DraggedWaypoint);

        if (stillActive)
        {
            auto dragOffset = Editor->GetMouseDragDelta(Editor->GetConfig().DragButtonIndex, 0.0f);
            ImVec2 targetPos = Editor->AlignPointToGrid(m_WaypointDragStart + dragOffset);

            m_WaypointDragCurrent = targetPos;
            if (auto* link = Editor->FindLink(m_DraggedWaypoint.Link); link && link->m_IsLive)
            {
                if (m_IsDraggingNewWaypoint)
                {
                    const size_t idx = (m_DraggedWaypoint.Index >= 0)
                        ? static_cast<size_t>(m_DraggedWaypoint.Index)
                        : 0;
                    if (link->m_Waypoints.size() == m_NewWaypointOriginalCount && idx <= link->m_Waypoints.size())
                    {
                        link->m_Waypoints.insert(
                            link->m_Waypoints.begin() + static_cast<std::ptrdiff_t>(idx),
                            Vec2{targetPos.x, targetPos.y});
                    }
                    else if (idx < link->m_Waypoints.size())
                    {
                        link->m_Waypoints[idx] = Vec2{targetPos.x, targetPos.y};
                    }
                    link->m_LabelWaypointIndex = static_cast<int>(idx);
                    link->UpdateEndpoints();
                    link->UpdateGeometry(true);
                    link->UpdateLabelGeometry();
                }
                else if (m_DraggedWaypoint.Index >= 0 &&
                         static_cast<size_t>(m_DraggedWaypoint.Index) < link->m_Waypoints.size())
                {
                    link->m_Waypoints[static_cast<size_t>(m_DraggedWaypoint.Index)] = Vec2{targetPos.x, targetPos.y};
                    link->UpdateEndpoints();
                    link->UpdateGeometry(true);
                    link->UpdateLabelGeometry();
                }
            }

            m_HasFrameDraggedWaypoint   = true;
            m_FrameWaypointDragFinished = false;
            m_FrameDraggedWaypoint      = DraggedWaypoint{
                m_DraggedWaypoint.Link,
                m_DraggedWaypoint.Index,
                m_WaypointDragStart,
                m_WaypointDragCurrent,
                m_IsDraggingNewWaypoint
            };
        }
        else
        {
            m_HasFrameDraggedWaypoint   = true;
            m_FrameWaypointDragFinished = true;
            m_FrameDraggedWaypoint      = DraggedWaypoint{
                m_DraggedWaypoint.Link,
                m_DraggedWaypoint.Index,
                m_WaypointDragStart,
                m_WaypointDragCurrent,
                m_IsDraggingNewWaypoint
            };

            m_IsDraggingWaypoint       = false;
            m_IsDraggingNewWaypoint    = false;
            m_NewWaypointOriginalCount = 0;
            m_DraggedWaypoint          = WaypointRef{};
            m_DraggedObject         = nullptr;
            m_Clear                 = true;
            m_IsActive              = false;
            return true;
        }

        return m_IsActive;
    }

    if (control.ActiveObject == m_DraggedObject)
    {
        auto dragOffset = Editor->GetMouseDragDelta(Editor->GetConfig().DragButtonIndex, 0.0f);

        if (Editor->ShouldSnapToGrid())
        {
            const auto draggedOrigin = m_DraggedObject->DragStartLocation();
            const auto snappedOrigin = Editor->AlignPointToGrid(draggedOrigin + dragOffset);
            dragOffset = snappedOrigin - draggedOrigin;
        }

        m_FrameDraggedNodes.clear();
        m_FrameDragFinished = false;
        for (auto object : m_Objects)
        {
            object->UpdateDrag(dragOffset);
            if (auto node = object->AsNode())
            {
                m_FrameDraggedNodes.push_back(DraggedNode{node->m_ID, node->m_DragStart, node->m_Bounds.Min});
            }
        }
    }
    else if (!control.ActiveObject)
    {
        m_FrameDraggedNodes.clear();
        for (auto object : m_Objects)
        {
            object->EndDrag();
            if (auto node = object->AsNode())
            {
                m_FrameDraggedNodes.push_back(DraggedNode{node->m_ID, node->m_DragStart, node->m_Bounds.Min});
            }
        }
        m_FrameDragFinished = true;

        m_Objects.resize(0);
        m_DraggedObject = nullptr;
        m_Clear = true;
        m_IsActive = false;
        return true;
    }

    return m_IsActive;
}

void ed::DragAction::ShowMetrics()
{
    EditorAction::ShowMetrics();

    auto getObjectName = [](Object* object)
    {
        if (!object) return "";
        else if (object->AsNode())  return "Node";
        else if (object->AsPin())   return "Pin";
        else if (object->AsLink())  return "Link";
        else return "";
    };

    ImGui::Text("%s:", GetName());
    ImGui::Text("    Active: %s", m_IsActive ? "yes" : "no");
    ImGui::Text("    Node: %s (%p)", getObjectName(m_DraggedObject), m_DraggedObject ? m_DraggedObject->ID().AsPointer() : nullptr);
}




//------------------------------------------------------------------------------
//
// Select Action
//
//------------------------------------------------------------------------------
ed::SelectAction::SelectAction(EditorContext* editor):
    EditorAction(editor),
    m_IsActive(false),
    m_SelectLinkMode(false),
    m_CommitSelection(false),
    m_StartPoint(),
    m_Animation(editor)
{
}

ed::EditorAction::AcceptResult ed::SelectAction::Accept(const Control& control)
{
    IM_ASSERT(!m_IsActive);

    if (m_IsActive)
        return False;

    auto& io = ImGui::GetIO();
    m_SelectLinkMode = io.KeyAlt;

    m_SelectedObjectsAtStart.clear();

    if (Editor->CanAcceptUserInput() && control.BackgroundHot && ImGui::IsMouseDragging(Editor->GetConfig().SelectButtonIndex, 1))
    {
        m_IsActive = true;
        m_StartPoint = ImGui_GetMouseClickPos(Editor->GetConfig().SelectButtonIndex);
        m_EndPoint   = m_StartPoint;
        Editor->ClearSelectedWaypoint();

        // Links and nodes cannot be selected together
        if ((m_SelectLinkMode && Editor->IsAnyNodeSelected()) ||
           (!m_SelectLinkMode && Editor->IsAnyLinkSelected()))
        {
            Editor->ClearSelection();
        }

        if (io.KeyCtrl)
            m_SelectedObjectsAtStart = Editor->GetSelectedObjects();
    }
    else if (control.BackgroundClickButtonIndex == Editor->GetConfig().SelectButtonIndex)
    {
        Editor->ClearSelection();
    }
    else if (control.ClickedWaypoint.IsValid() &&
             control.ClickedButtonIndex == Editor->GetConfig().SelectButtonIndex)
    {
        if (auto* link = Editor->FindLink(control.ClickedWaypoint.Link))
        {
            if (Editor->IsAnyNodeSelected())
                Editor->ClearSelection();

            if (!Editor->IsSelected(link))
                Editor->SetSelectedObject(link);

            Editor->SelectWaypoint(control.ClickedWaypoint.Link, control.ClickedWaypoint.Index);
        }
    }
    else if (control.ClickedButtonIndex == Editor->GetConfig().SelectButtonIndex)
    {
        Object* clickedObject = control.ClickedNode ? static_cast<Object*>(control.ClickedNode) : static_cast<Object*>(control.ClickedLink);

        if (clickedObject)
        {
            Editor->ClearSelectedWaypoint();

            // Links and nodes cannot be selected together
            if ((clickedObject->AsLink() && Editor->IsAnyNodeSelected()) ||
                (clickedObject->AsNode() && Editor->IsAnyLinkSelected()))
            {
                Editor->ClearSelection();
            }

            if (io.KeyCtrl)
                Editor->ToggleObjectSelection(clickedObject);
            else
                Editor->SetSelectedObject(clickedObject);
        }
    }

    if (m_IsActive)
        m_Animation.Stop();

    return m_IsActive ? True : False;
}

bool ed::SelectAction::Process(const Control& control)
{
    IM_UNUSED(control);

    if (m_CommitSelection)
    {
        Editor->ClearSelection();
        for (auto object : m_CandidateObjects)
            Editor->SelectObject(object);

        m_CandidateObjects.clear();

        m_CommitSelection = false;
    }

    if (!m_IsActive)
        return false;

    if (ImGui::IsMouseDragging(Editor->GetConfig().SelectButtonIndex, 0))
    {
        m_EndPoint = ImGui::GetMousePos();

        auto topLeft     = ImVec2(std::min(m_StartPoint.x, m_EndPoint.x), std::min(m_StartPoint.y, m_EndPoint.y));
        auto bottomRight = ImVec2(ImMax(m_StartPoint.x, m_EndPoint.x), ImMax(m_StartPoint.y, m_EndPoint.y));
        auto rect        = ImRect(topLeft, bottomRight);
        if (rect.GetWidth() <= 0)
            rect.Max.x = rect.Min.x + 1;
        if (rect.GetHeight() <= 0)
            rect.Max.y = rect.Min.y + 1;

        vector<Node*> nodes;
        vector<Link*> links;

        if (m_SelectLinkMode)
        {
            Editor->FindLinksInRect(rect, links);
            m_CandidateObjects.assign(links.begin(), links.end());
        }
        else
        {
            Editor->FindNodesInRect(rect, nodes);
            m_CandidateObjects.assign(nodes.begin(), nodes.end());
        }

        m_CandidateObjects.insert(m_CandidateObjects.end(), m_SelectedObjectsAtStart.begin(), m_SelectedObjectsAtStart.end());
        std::sort(m_CandidateObjects.begin(), m_CandidateObjects.end());
        m_CandidateObjects.erase(std::unique(m_CandidateObjects.begin(), m_CandidateObjects.end()), m_CandidateObjects.end());
    }
    else
    {
        m_IsActive = false;

        m_Animation.Play(c_SelectionFadeOutDuration);

        m_CommitSelection = true;

        return true;
    }

    return m_IsActive;
}

void ed::SelectAction::ShowMetrics()
{
    EditorAction::ShowMetrics();

    ImGui::Text("%s:", GetName());
    ImGui::Text("    Active: %s", m_IsActive ? "yes" : "no");
}

void ed::SelectAction::Draw(ImDrawList* drawList)
{
    if (!m_IsActive && !m_Animation.IsPlaying())
        return;

    const auto alpha = m_Animation.IsPlaying() ? ImEasing::EaseOutQuad(1.0f, -1.0f, m_Animation.GetProgress()) : 1.0f;

    const auto fillColor    = Editor->GetColor(m_SelectLinkMode ? StyleColor_LinkSelRect       : StyleColor_NodeSelRect, alpha);
    const auto outlineColor = Editor->GetColor(m_SelectLinkMode ? StyleColor_LinkSelRectBorder : StyleColor_NodeSelRectBorder, alpha);

    drawList->ChannelsSetCurrent(c_BackgroundChannel_SelectionRect);

    auto min  = ImVec2(std::min(m_StartPoint.x, m_EndPoint.x), std::min(m_StartPoint.y, m_EndPoint.y));
    auto max  = ImVec2(ImMax(m_StartPoint.x, m_EndPoint.x), ImMax(m_StartPoint.y, m_EndPoint.y));

    drawList->AddRectFilled(min, max, fillColor);
    drawList->AddRect(min, max, outlineColor);
}




//------------------------------------------------------------------------------
//
// Context Menu Action
//
//------------------------------------------------------------------------------
ed::ContextMenuAction::ContextMenuAction(EditorContext* editor):
    EditorAction(editor),
    m_CandidateMenu(Menu::None),
    m_CurrentMenu(Menu::None),
    m_ContextId(),
    m_CandidateWaypoint(),
    m_CurrentWaypoint(),
    m_LinkClickPos(0, 0),
    m_LinkInsertIndex(-1)
{
}

ed::EditorAction::AcceptResult ed::ContextMenuAction::Accept(const Control& control)
{
    const auto isPressed  = ImGui::IsMouseClicked(Editor->GetConfig().ContextMenuButtonIndex);
    const auto isReleased = ImGui::IsMouseReleased(Editor->GetConfig().ContextMenuButtonIndex);
    const float dragThreshold = (Editor->GetConfig().ContextMenuButtonIndex == Editor->GetConfig().NavigateButtonIndex) ? -1.0f : 1000.0f;
    const auto isDragging = ImGui::IsMouseDragging(Editor->GetConfig().ContextMenuButtonIndex, dragThreshold);

    if (isPressed || isReleased || isDragging)
    {
        Menu candidateMenu = ContextMenuAction::None;
        ObjectId contextId;
        WaypointRef candidateWaypoint;

        if (control.HotWaypoint.IsValid())
        {
            candidateMenu     = Waypoint;
            contextId         = control.HotWaypoint.Link;
            candidateWaypoint = control.HotWaypoint;
        }
        else if (auto hotObejct = control.HotObject)
        {
            if (hotObejct->AsNode())
                candidateMenu = Node;
            else if (hotObejct->AsPin())
                candidateMenu = Pin;
            else if (hotObejct->AsLink())
                candidateMenu = Link;

            if (candidateMenu != None)
                contextId = hotObejct->ID();
        }
        else if (control.BackgroundHot)
            candidateMenu = Background;

        const bool canvasHoveredUnobstructed =
            ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem);

        if (isPressed)
        {
            if (!canvasHoveredUnobstructed)
            {
                Reject();
                return False;
            }
            m_CandidateMenu     = candidateMenu;
            m_ContextId         = contextId;
            m_CandidateWaypoint = candidateWaypoint;
            return Possible;
        }
        else if (isReleased && canvasHoveredUnobstructed &&
                 m_CandidateMenu == candidateMenu && m_ContextId == contextId &&
                 m_CandidateWaypoint == candidateWaypoint)
        {
            m_CurrentMenu       = m_CandidateMenu;
            m_CurrentWaypoint   = m_CandidateWaypoint;
            m_CandidateMenu     = ContextMenuAction::None;
            m_CandidateWaypoint = WaypointRef{};

            if (m_CurrentMenu == Link && control.HotLink)
            {
                m_LinkClickPos    = ImGui::GetMousePos();
                m_LinkInsertIndex = control.HotLink->FindInsertIndex(m_LinkClickPos);
            }
            else
            {
                m_LinkClickPos    = ImVec2(0, 0);
                m_LinkInsertIndex = -1;
            }
            return True;
        }
        else
        {
            m_CandidateMenu     = None;
            m_CurrentMenu       = None;
            m_ContextId         = ObjectId();
            m_CandidateWaypoint = WaypointRef{};
            m_CurrentWaypoint   = WaypointRef{};
            m_LinkClickPos      = ImVec2(0, 0);
            m_LinkInsertIndex   = -1;
            return False;
        }
    }

    return False;
}

bool ed::ContextMenuAction::Process(const Control& control)
{
    IM_UNUSED(control);

    m_CandidateMenu     = None;
    m_CurrentMenu       = None;
    m_ContextId         = ObjectId();
    m_CandidateWaypoint = WaypointRef{};
    m_CurrentWaypoint   = WaypointRef{};
    m_LinkClickPos      = ImVec2(0, 0);
    m_LinkInsertIndex   = -1;
    return false;
}

void ed::ContextMenuAction::Reject()
{
    m_CandidateMenu     = None;
    m_CurrentMenu       = None;
    m_ContextId         = ObjectId();
    m_CandidateWaypoint = WaypointRef{};
    m_CurrentWaypoint   = WaypointRef{};
    m_LinkClickPos      = ImVec2(0, 0);
    m_LinkInsertIndex   = -1;
}

void ed::ContextMenuAction::ShowMetrics()
{
    EditorAction::ShowMetrics();

    auto getMenuName = [](Menu menu)
    {
        switch (menu)
        {
            default:
            case None:        return "None";
            case Node:        return "Node";
            case Pin:         return "Pin";
            case Link:        return "Link";
            case Waypoint:    return "Waypoint";
            case Background:  return "Background";
        }
    };


    ImGui::Text("%s:", GetName());
    ImGui::Text("    Menu: %s", getMenuName(m_CurrentMenu));
}

bool ed::ContextMenuAction::ShowNodeContextMenu(NodeId* nodeId)
{
    if (m_CurrentMenu != Node)
        return false;

    *nodeId = m_ContextId.AsNodeId();
    Editor->SetUserContext();
    return true;
}

bool ed::ContextMenuAction::ShowPinContextMenu(PinId* pinId)
{
    if (m_CurrentMenu != Pin)
        return false;

    *pinId = m_ContextId.AsPinId();
    Editor->SetUserContext();
    return true;
}

bool ed::ContextMenuAction::ShowLinkContextMenu(LinkId* linkId, ImVec2* outCanvasPos, int* outInsertIndex)
{
    if (m_CurrentMenu != Link)
        return false;

    *linkId = m_ContextId.AsLinkId();
    if (outCanvasPos)   *outCanvasPos   = m_LinkClickPos;
    if (outInsertIndex) *outInsertIndex = m_LinkInsertIndex;
    Editor->SetUserContext();
    return true;
}

bool ed::ContextMenuAction::ShowWaypointContextMenu(LinkId* linkId, int* waypointIndex)
{
    if (m_CurrentMenu != Waypoint || !m_CurrentWaypoint.IsValid())
        return false;

    if (linkId)        *linkId        = m_CurrentWaypoint.Link;
    if (waypointIndex) *waypointIndex = m_CurrentWaypoint.Index;
    Editor->SetUserContext();
    return true;
}

bool ed::ContextMenuAction::ShowBackgroundContextMenu()
{
    if (m_CurrentMenu != Background)
        return false;

    Editor->SetUserContext();
    return true;
}




//------------------------------------------------------------------------------
//
// Create Item Action
//
//------------------------------------------------------------------------------
ed::CreateItemAction::CreateItemAction(EditorContext* editor):
    EditorAction(editor),
    m_InActive(false),
    m_NextStage(None),
    m_CurrentStage(None),
    m_ItemType(NoItem),
    m_UserAction(Unknown),
    m_LinkColor(IM_COL32_WHITE),
    m_LinkThickness(1.0f),
    m_LinkStart(nullptr),
    m_LinkEnd(nullptr),

    m_IsActive(false),
    m_DraggedPin(nullptr),

    m_IsInGlobalSpace(false)
{
}

ed::EditorAction::AcceptResult ed::CreateItemAction::Accept(const Control& control)
{
    IM_ASSERT(!m_IsActive);

    if (m_IsActive)
        return EditorAction::False;

    if (control.ActivePin && ImGui::IsMouseDragging(Editor->GetConfig().DragButtonIndex, 1))
    {
        m_DraggedPin = control.ActivePin;
        DragStart(m_DraggedPin);

        Editor->ClearSelection();
    }
    else if (control.HotPin)
    {
        return EditorAction::Possible;
    }
    else
        return EditorAction::False;

    m_IsActive = true;

    return EditorAction::True;
}

bool ed::CreateItemAction::Process(const Control& control)
{
    IM_ASSERT(m_IsActive);

    if (!m_IsActive)
        return false;

    if (m_DraggedPin && control.ActivePin == m_DraggedPin && (m_CurrentStage == Possible))
    {
        const auto draggingFromSource = (m_DraggedPin->m_Kind == PinKind::Output);

        ed::Pin cursorPin(Editor, 0, draggingFromSource ? PinKind::Input : PinKind::Output);
        cursorPin.m_Pivot    = ImRect(ImGui::GetMousePos(), ImGui::GetMousePos());
        cursorPin.m_Dir      = -m_DraggedPin->m_Dir;
        cursorPin.m_Strength =  m_DraggedPin->m_Strength;

        ed::Link candidate(Editor, 0);
        candidate.m_Color    = m_LinkColor;
        candidate.m_StartPin = draggingFromSource ? m_DraggedPin : &cursorPin;
        candidate.m_EndPin   = draggingFromSource ? &cursorPin : m_DraggedPin;

        ed::Pin*& freePin  = draggingFromSource ? candidate.m_EndPin : candidate.m_StartPin;

        if (control.HotPin)
        {
            DropPin(control.HotPin);

            if (m_UserAction == UserAccept)
                freePin = control.HotPin;
        }
        else if (control.BackgroundHot || control.HotNode)
            DropNode();
        else
            DropNothing();

        auto drawList = Editor->GetDrawList();
        drawList->ChannelsSetCurrent(c_LinkChannel_NewLink);

        candidate.UpdateEndpoints();
        candidate.UpdateGeometry(true);
        candidate.Draw(drawList, m_LinkColor, m_LinkThickness);
    }
    else if (m_CurrentStage == Possible || !control.ActivePin)
    {
        if (!Editor->CanAcceptUserInput())
        {
            m_DraggedPin = nullptr;
            DropNothing();
        }

        DragEnd();
        m_IsActive = false;
    }

    return m_IsActive;
}

void ed::CreateItemAction::ShowMetrics()
{
    EditorAction::ShowMetrics();

    auto getStageName = [](Stage stage)
    {
        switch (stage)
        {
            case None:     return "None";
            case Possible: return "Possible";
            case Create:   return "Create";
            default:       return "<unknown>";
        }
    };

    auto getActionName = [](Action action)
    {
        switch (action)
        {
            default:
            case Unknown:     return "Unknown";
            case UserReject:  return "Reject";
            case UserAccept:  return "Accept";
        }
    };

    auto getItemName = [](Type item)
    {
        switch (item)
        {
            default:
            case NoItem: return "None";
            case Node:   return "Node";
            case Link:   return "Link";
        }
    };

    ImGui::Text("%s:", GetName());
    ImGui::Text("    Stage: %s", getStageName(m_CurrentStage));
    ImGui::Text("    User Action: %s", getActionName(m_UserAction));
    ImGui::Text("    Item Type: %s", getItemName(m_ItemType));
}

void ed::CreateItemAction::SetStyle(ImU32 color, float thickness)
{
    m_LinkColor     = color;
    m_LinkThickness = thickness;
}

bool ed::CreateItemAction::Begin()
{
    IM_ASSERT(false == m_InActive);

    m_InActive        = true;
    m_CurrentStage    = m_NextStage;
    m_UserAction      = Unknown;
    m_LinkColor       = IM_COL32_WHITE;
    m_LinkThickness   = 1.0f;

    if (m_CurrentStage == None)
        return false;

    m_LastChannel = Editor->GetDrawList()->_Splitter._Current;

    return true;
}

void ed::CreateItemAction::End()
{
    IM_ASSERT(m_InActive);

    if (m_IsInGlobalSpace)
    {
        ImGui::PopClipRect();
        Editor->Resume(SuspendFlags::KeepSplitter);

        auto currentChannel = Editor->GetDrawList()->_Splitter._Current;
        if (currentChannel != m_LastChannel)
            Editor->GetDrawList()->ChannelsSetCurrent(m_LastChannel);

        m_IsInGlobalSpace = false;
    }

    m_InActive = false;
}

void ed::CreateItemAction::DragStart(Pin* startPin)
{
    IM_ASSERT(!m_InActive);

    m_NextStage = Possible;
    m_LinkStart = startPin;
    m_LinkEnd   = nullptr;
}

void ed::CreateItemAction::DragEnd()
{
    IM_ASSERT(!m_InActive);

    if (m_CurrentStage == Possible && m_UserAction == UserAccept)
    {
        m_NextStage = Create;
    }
    else
    {
        m_NextStage = None;
        m_ItemType  = NoItem;
        m_LinkStart = nullptr;
        m_LinkEnd   = nullptr;
    }
}

void ed::CreateItemAction::DropPin(Pin* endPin)
{
    IM_ASSERT(!m_InActive);

    m_ItemType = Link;
    m_LinkEnd  = endPin;
}

void ed::CreateItemAction::DropNode()
{
    IM_ASSERT(!m_InActive);

    m_ItemType = Node;
    m_LinkEnd  = nullptr;
}

void ed::CreateItemAction::DropNothing()
{
    IM_ASSERT(!m_InActive);

    m_ItemType = NoItem;
    m_LinkEnd  = nullptr;
}

ed::CreateItemAction::Result ed::CreateItemAction::RejectItem()
{
    IM_ASSERT(m_InActive);

    if (!m_InActive || m_CurrentStage == None || m_ItemType == NoItem)
        return Indeterminate;

    m_UserAction = UserReject;

    return True;
}

ed::CreateItemAction::Result ed::CreateItemAction::AcceptItem()
{
    IM_ASSERT(m_InActive);

    if (!m_InActive || m_CurrentStage == None || m_ItemType == NoItem)
        return Indeterminate;

    m_UserAction = UserAccept;

    if (m_CurrentStage == Create)
    {
        m_NextStage = None;
        m_ItemType  = NoItem;
        m_LinkStart = nullptr;
        m_LinkEnd   = nullptr;
        return True;
    }
    else
        return False;
}

ed::CreateItemAction::Result ed::CreateItemAction::QueryLink(PinId* startId, PinId* endId)
{
    IM_ASSERT(m_InActive);

    if (!m_InActive || m_CurrentStage == None || m_ItemType != Link)
        return Indeterminate;

    auto linkStartId = m_LinkStart->m_ID;
    auto linkEndId   = m_LinkEnd->m_ID;

    *startId = linkStartId;
    *endId   = linkEndId;

    Editor->SetUserContext(true);

    if (!m_IsInGlobalSpace)
    {
        Editor->Suspend(SuspendFlags::KeepSplitter);

        auto rect = Editor->GetRect();
        ImGui::PushClipRect(rect.Min + ImVec2(1, 1), rect.Max - ImVec2(1, 1), false);
        m_IsInGlobalSpace = true;
    }

    return True;
}

ed::CreateItemAction::Result ed::CreateItemAction::QueryNode(PinId* pinId)
{
    IM_ASSERT(m_InActive);

    if (!m_InActive || m_CurrentStage == None || m_ItemType != Node)
        return Indeterminate;

    *pinId = m_LinkStart ? m_LinkStart->m_ID : 0;

    Editor->SetUserContext(true);

    if (!m_IsInGlobalSpace)
    {
        Editor->Suspend(SuspendFlags::KeepSplitter);

        auto rect = Editor->GetRect();
        ImGui::PushClipRect(rect.Min + ImVec2(1, 1), rect.Max - ImVec2(1, 1), false);
        m_IsInGlobalSpace = true;
    }

    return True;
}




//------------------------------------------------------------------------------
//
// Delete Items Action
//
//------------------------------------------------------------------------------
ed::DeleteItemsAction::DeleteItemsAction(EditorContext* editor):
    EditorAction(editor),
    m_IsActive(false),
    m_InInteraction(false),
    m_CurrentItemType(Unknown),
    m_UserAction(Undetermined)
{
}

void ed::DeleteItemsAction::DeleteDeadLinks(NodeId nodeId)
{
    vector<ed::Link*> links;
    Editor->FindLinksForNode(nodeId, links, true);
    for (auto link : links)
    {
        link->m_DeleteOnNewFrame = true;

        auto it = std::find(m_CandidateObjects.begin(), m_CandidateObjects.end(), link);
        if (it != m_CandidateObjects.end())
            continue;

        m_CandidateObjects.push_back(link);
    }
}

void ed::DeleteItemsAction::DeleteDeadPins(NodeId nodeId)
{
    auto node = Editor->FindNode(nodeId);
    if (!node)
        return;

    for (auto pin = node->m_LastPin; pin; pin = pin->m_PreviousPin)
        pin->m_DeleteOnNewFrame = true;
}

ed::EditorAction::AcceptResult ed::DeleteItemsAction::Accept(const Control& control)
{
    IM_ASSERT(!m_IsActive);

    if (m_IsActive)
        return False;

    auto& io = ImGui::GetIO();
    if (Editor->CanAcceptUserInput() && ImGui::IsKeyPressed(ImGuiKey_Delete) && Editor->AreShortcutsEnabled())
    {
        if (Editor->HasValidSelectedWaypoint())
        {
            Editor->RequestDeleteWaypoint(Editor->GetSelectedWaypointRef());
            return False;
        }
        auto& selection = Editor->GetSelectedObjects();
        if (!selection.empty())
        {
            m_CandidateObjects = selection;
            m_IsActive = true;
            return True;
        }
    }
    else if (control.ClickedLink && !control.ClickedWaypoint.IsValid() &&
             control.ClickedButtonIndex == Editor->GetConfig().SelectButtonIndex && io.KeyAlt)
    {
        m_CandidateObjects.clear();
        m_CandidateObjects.push_back(control.ClickedLink);
        m_IsActive = true;
        return True;
    }

    else if (!m_ManuallyDeletedObjects.empty())
    {
        m_CandidateObjects = m_ManuallyDeletedObjects;
        m_ManuallyDeletedObjects.clear();
        m_IsActive = true;
        return True;
    }

    return m_IsActive ? True : False;
}

bool ed::DeleteItemsAction::Process(const Control& control)
{
    IM_UNUSED(control);

    if (!m_IsActive)
        return false;

    m_IsActive = false;
    return true;
}

void ed::DeleteItemsAction::ShowMetrics()
{
    EditorAction::ShowMetrics();

    //auto getObjectName = [](Object* object)
    //{
    //    if (!object) return "";
    //    else if (object->AsNode()) return "Node";
    //    else if (object->AsPin())  return "Pin";
    //    else if (object->AsLink()) return "Link";
    //    else return "";
    //};

    ImGui::Text("%s:", GetName());
    ImGui::Text("    Active: %s", m_IsActive ? "yes" : "no");
    //ImGui::Text("    Node: %s (%d)", getObjectName(DeleteItemsgedNode), DeleteItemsgedNode ? DeleteItemsgedNode->ID : 0);
}

bool ed::DeleteItemsAction::Add(Object* object)
{
    if (Editor->GetCurrentAction() != nullptr)
        return false;

    m_ManuallyDeletedObjects.push_back(object);

    return true;
}

bool ed::DeleteItemsAction::Begin()
{
    if (!m_IsActive)
        return false;

    IM_ASSERT(!m_InInteraction);
    m_InInteraction = true;

    m_CurrentItemType = Unknown;
    m_UserAction      = Undetermined;

    return m_IsActive;
}

void ed::DeleteItemsAction::End()
{
    if (!m_IsActive)
        return;

    IM_ASSERT(m_InInteraction);
    m_InInteraction = false;
}

bool ed::DeleteItemsAction::QueryLink(LinkId* linkId, PinId* startId, PinId* endId)
{
    ObjectId objectId;
    if (!QueryItem(&objectId, Link))
        return false;

    if (auto id = objectId.AsLinkId())
        *linkId = id;
    else
        return false;

    if (startId || endId)
    {
        auto link = Editor->FindLink(*linkId);
        if (startId)
            *startId = link->m_StartPin->m_ID;
        if (endId)
            *endId = link->m_EndPin->m_ID;
    }

    return true;
}

bool ed::DeleteItemsAction::QueryNode(NodeId* nodeId)
{
    ObjectId objectId;
    if (!QueryItem(&objectId, Node))
        return false;

    if (auto id = objectId.AsNodeId())
        *nodeId = id;
    else
        return false;

    return true;
}

bool ed::DeleteItemsAction::QueryItem(ObjectId* itemId, IteratorType itemType)
{
    if (!m_InInteraction)
        return false;

    if (m_CurrentItemType != itemType)
    {
        m_CurrentItemType    = itemType;
        m_CandidateItemIndex = 0;
    }
    else if (m_UserAction == Undetermined)
    {
        RejectItem();
    }

    m_UserAction = Undetermined;

    auto itemCount = (int)m_CandidateObjects.size();
    while (m_CandidateItemIndex < itemCount)
    {
        auto item = m_CandidateObjects[m_CandidateItemIndex];
        if (itemType == Node)
        {
            if (auto node = item->AsNode())
            {
                *itemId = node->m_ID;
                return true;
            }
        }
        else if (itemType == Link)
        {
            if (auto link = item->AsLink())
            {
                *itemId = link->m_ID;
                return true;
            }
        }

        ++m_CandidateItemIndex;
    }

    if (m_CandidateItemIndex == itemCount)
        m_CurrentItemType = Unknown;

    return false;
}

bool ed::DeleteItemsAction::AcceptItem(bool deleteDependencies)
{
    if (!m_InInteraction)
        return false;

    m_UserAction = Accepted;

    RemoveItem(deleteDependencies);

    return true;
}

void ed::DeleteItemsAction::RejectItem()
{
    if (!m_InInteraction)
        return;

    m_UserAction = Rejected;

    DropCurrentItem();
}

void ed::DeleteItemsAction::RemoveItem(bool deleteDependencies)
{
    auto item = DropCurrentItem();

    Editor->DeselectObject(item);

    item->m_DeleteOnNewFrame = true;

    if (deleteDependencies && m_CurrentItemType == Node)
    {
        auto node = item->ID().AsNodeId();
        DeleteDeadLinks(node);
        DeleteDeadPins(node);
    }

    if (m_CurrentItemType == Link)
        Editor->NotifyLinkDeleted(item->AsLink());
}

ed::Object* ed::DeleteItemsAction::DropCurrentItem()
{
    auto item = m_CandidateObjects[m_CandidateItemIndex];
    m_CandidateObjects.erase(m_CandidateObjects.begin() + m_CandidateItemIndex);

    return item;
}




//------------------------------------------------------------------------------
//
// Node Builder
//
//------------------------------------------------------------------------------
ed::NodeBuilder::NodeBuilder(EditorContext* editor):
    Editor(editor),
    m_CurrentNode(nullptr),
    m_CurrentPin(nullptr),
    m_HasExplicitSize(false),
    m_PinSavedLastItemRect(0.0f, 0.0f, 0.0f, 0.0f)
{
}

ed::NodeBuilder::~NodeBuilder()
{
    m_Splitter.ClearFreeMemory();
    m_PinSplitter.ClearFreeMemory();
}

void ed::NodeBuilder::Begin(NodeId nodeId, const ImVec2& position, const ImVec2& size)
{
    IM_ASSERT(nullptr == m_CurrentNode);

    m_CurrentNode = Editor->GetNode(nodeId);

    const ImVec2 flooredPos = ImFloor(position);
    if (size.x > 0.0f && size.y > 0.0f)
    {
        m_HasExplicitSize = true;
        m_CurrentNode->m_Bounds.Min = flooredPos;
        m_CurrentNode->m_Bounds.Max = flooredPos + ImFloor(size);
    }
    else
    {
        m_HasExplicitSize = false;
        const ImVec2 prevSize = m_CurrentNode->m_Bounds.GetSize();
        m_CurrentNode->m_Bounds.Min = flooredPos;
        m_CurrentNode->m_Bounds.Max = flooredPos + prevSize;
    }

    // Position node on screen
    ImGui::SetCursorScreenPos(m_CurrentNode->m_Bounds.Min);

    auto& editorStyle = Editor->GetStyle();

    const auto alpha = ImGui::GetStyle().Alpha;

    m_CurrentNode->m_IsLive           = true;
    m_CurrentNode->m_LastPin          = nullptr;
    m_CurrentNode->m_Color            = Editor->GetColor(StyleColor_NodeBg, alpha);
    m_CurrentNode->m_BorderColor      = Editor->GetColor(StyleColor_NodeBorder, alpha);
    m_CurrentNode->m_BorderWidth      = editorStyle.NodeBorderWidth;
    m_CurrentNode->m_Rounding         = editorStyle.NodeRounding;
    m_CurrentNode->m_HighlightConnectedLinks = editorStyle.HighlightConnectedLinks != 0.0f;

    // Grow channel list and select user channel
    if (auto drawList = Editor->GetDrawList())
    {
        m_CurrentNode->m_Channel = drawList->_Splitter._Count;
        ImDrawList_ChannelsGrow(drawList, drawList->_Splitter._Count + c_ChannelsPerNode);
        drawList->ChannelsSetCurrent(m_CurrentNode->m_Channel + c_NodeContentChannel);

        m_Splitter.Clear();
        ImDrawList_SwapSplitter(drawList, m_Splitter);
    }

    // Begin outer group
    ImGui::BeginGroup();

    // Apply frame padding. Begin inner group if necessary.
    if (editorStyle.NodePadding.x != 0 || editorStyle.NodePadding.y != 0 || editorStyle.NodePadding.z != 0 || editorStyle.NodePadding.w != 0)
    {
        ImGui::SetCursorPos(ImGui::GetCursorPos() + ImVec2(editorStyle.NodePadding.x, editorStyle.NodePadding.y));
        ImGui::BeginGroup();
    }

    // Isolate LastItemData.Rect from any preceding canvas/node item (such as Canvas::Begin()'s
    // m_ViewRect dummy or a previous node) so ImGui::EndGroup() — which incorporates
    // g.LastItemData.Rect.Max since ImGui #7543 — cannot leak outside bounds into this node.
    if (auto* g = ImGui::GetCurrentContext())
    {
        const ImVec2 cursorPos = ImGui::GetCursorScreenPos();
        g->LastItemData.Rect = ImRect(cursorPos, cursorPos);
    }
}

void ed::NodeBuilder::End(ImVec2* outMeasured)
{
    IM_ASSERT(nullptr != m_CurrentNode);

    if (auto drawList = Editor->GetDrawList())
    {
        IM_ASSERT(drawList->_Splitter._Count == 1); // Did you forgot to call drawList->ChannelsMerge()?
        ImDrawList_SwapSplitter(drawList, m_Splitter);
    }

    // Apply frame padding. This must be done in this convoluted way if outer group
    // size must contain inner group padding.
    auto& editorStyle = Editor->GetStyle();
    if (editorStyle.NodePadding.x != 0 || editorStyle.NodePadding.y != 0 || editorStyle.NodePadding.z != 0 || editorStyle.NodePadding.w != 0)
    {
        ImGui::EndGroup();
        ImGui::SameLine(0, editorStyle.NodePadding.z);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(0.0f, 0.0f));
        ImGui::Dummy(ImVec2(0, 0)); // bump cursor at the end of the line and move to next one
        ImGui::Dummy(ImVec2(0, editorStyle.NodePadding.w)); // apply padding
        ImGui::PopStyleVar();
    }

    // End outer group.
    ImGui::EndGroup();

    m_NodeRect = ImGui_GetItemRect();
    ImRect_Floor(m_NodeRect);

    if (outMeasured != nullptr)
    {
        *outMeasured = m_NodeRect.GetSize();
    }

    if (!m_HasExplicitSize)
    {
        m_CurrentNode->m_Bounds.Max = m_CurrentNode->m_Bounds.Min + m_NodeRect.GetSize();
    }

    m_HasExplicitSize = false;
    m_CurrentNode = nullptr;
}

void ed::NodeBuilder::BeginPin(PinId pinId, PinKind kind)
{
    IM_ASSERT(nullptr != m_CurrentNode);
    IM_ASSERT(nullptr == m_CurrentPin);

    auto& editorStyle = Editor->GetStyle();

    m_CurrentPin = Editor->GetPin(pinId, kind);
    m_CurrentPin->m_Node = m_CurrentNode;

    m_CurrentPin->m_IsLive      = true;
    m_CurrentPin->m_Color       = Editor->GetColor(StyleColor_PinRect);
    m_CurrentPin->m_BorderColor = Editor->GetColor(StyleColor_PinRectBorder);
    m_CurrentPin->m_BorderWidth = editorStyle.PinBorderWidth;
    m_CurrentPin->m_Rounding    = editorStyle.PinRounding;
    m_CurrentPin->m_Corners     = static_cast<int>(editorStyle.PinCorners);
    m_CurrentPin->m_Radius      = editorStyle.PinRadius;
    m_CurrentPin->m_ArrowSize   = editorStyle.PinArrowSize;
    m_CurrentPin->m_ArrowWidth  = editorStyle.PinArrowWidth;
    m_CurrentPin->m_Dir         = kind == PinKind::Output ? editorStyle.SourceDirection : editorStyle.TargetDirection;
    m_CurrentPin->m_Strength    = editorStyle.LinkStrength;
    m_CurrentPin->m_SnapLinkToDir = editorStyle.SnapLinkToPinDir != 0.0f;

    m_CurrentPin->m_PreviousPin = m_CurrentNode->m_LastPin;
    m_CurrentNode->m_LastPin    = m_CurrentPin;

    m_PivotAlignment          = editorStyle.PivotAlignment;
    m_PivotSize               = editorStyle.PivotSize;
    m_PivotScale              = editorStyle.PivotScale;
    m_ResolvePinRect          = true;
    m_ResolvePivot            = true;

    if (auto drawList = Editor->GetDrawList())
    {
        m_PinSplitter.Clear();
        ImDrawList_SwapSplitter(drawList, m_PinSplitter);
    }

    ImGui::BeginGroup();

    // Isolate LastItemData.Rect from any preceding item so an empty draw-list-only pin group
    // cannot leak prior bounds (e.g. m_ViewRect or a previous node) into the enclosing node's
    // CursorMaxPos via ImGui::EndGroup() (ImGui #7543).
    if (auto* g = ImGui::GetCurrentContext())
    {
        m_PinSavedLastItemRect = g->LastItemData.Rect;
        const ImVec2 cursorPos = ImGui::GetCursorScreenPos();
        g->LastItemData.Rect = ImRect(cursorPos, cursorPos);
    }
}

void ed::NodeBuilder::EndPin()
{
    IM_ASSERT(nullptr != m_CurrentPin);

    if (auto drawList = Editor->GetDrawList())
    {
        IM_ASSERT(drawList->_Splitter._Count == 1); // Did you forgot to call drawList->ChannelsMerge()?
        ImDrawList_SwapSplitter(drawList, m_PinSplitter);
    }

    // If the caller provided an explicit PinRect() and submitted no ImGui items inside
    // BeginPin..EndPin (draw-list-only pin), skip emitting a 0x0 layout item and restore
    // the enclosing node group's CursorMaxPos/LastItemData.Rect so repeated pins never
    // accumulate ItemSpacing.y into measured node content bounds.
    bool skippedEmptyExplicitPin = false;
    ImVec2 savedParentCursorMaxPos(0.0f, 0.0f);
    if (!m_ResolvePinRect)
    {
        if (auto* g = ImGui::GetCurrentContext(); g && g->CurrentWindow && !g->GroupStack.empty())
        {
            ImGuiGroupData& groupData = g->GroupStack.back();
            ImGuiWindow* window = g->CurrentWindow;
            const ImVec2 origin = groupData.BackupCursorPos;
            const bool noItemsSubmitted =
                window->DC.CursorPos.x == origin.x &&
                window->DC.CursorPos.y == origin.y &&
                window->DC.CursorMaxPos.x == origin.x &&
                window->DC.CursorMaxPos.y == origin.y &&
                g->LastItemData.Rect.Min.x == origin.x &&
                g->LastItemData.Rect.Min.y == origin.y &&
                g->LastItemData.Rect.Max.x == origin.x &&
                g->LastItemData.Rect.Max.y == origin.y;
            if (noItemsSubmitted)
            {
                skippedEmptyExplicitPin = true;
                savedParentCursorMaxPos = groupData.BackupCursorMaxPos;
                groupData.EmitItem = false;
            }
        }
    }

    ImGui::EndGroup();

    if (skippedEmptyExplicitPin)
    {
        if (auto* g = ImGui::GetCurrentContext(); g && g->CurrentWindow)
        {
            g->CurrentWindow->DC.CursorMaxPos = savedParentCursorMaxPos;
            g->LastItemData.Rect = m_PinSavedLastItemRect;
        }
    }

    if (m_ResolvePinRect)
        m_CurrentPin->m_Bounds = ImGui_GetItemRect();

    if (m_ResolvePivot)
    {
        auto& pinRect = m_CurrentPin->m_Bounds;

        if (m_PivotSize.x < 0)
            m_PivotSize.x = pinRect.GetWidth();
        if (m_PivotSize.y < 0)
            m_PivotSize.y = pinRect.GetHeight();

        m_CurrentPin->m_Pivot.Min = pinRect.Min + ImMul(pinRect.GetSize(), m_PivotAlignment);
        m_CurrentPin->m_Pivot.Max = m_CurrentPin->m_Pivot.Min + ImMul(m_PivotSize, m_PivotScale);
    }

    // #debug: Draw pin bounds
    //Editor->GetDrawList()->AddRect(m_CurrentPin->m_Bounds.Min, m_CurrentPin->m_Bounds.Max, IM_COL32(255, 255, 0, 255));

    // #debug: Draw pin pivot rectangle
    //Editor->GetDrawList()->AddRect(m_CurrentPin->m_Pivot.Min, m_CurrentPin->m_Pivot.Max, IM_COL32(255, 0, 255, 255));

    m_CurrentPin = nullptr;
}

void ed::NodeBuilder::PinRect(const ImVec2& a, const ImVec2& b)
{
    IM_ASSERT(nullptr != m_CurrentPin);

    m_CurrentPin->m_Bounds = ImRect(a, b);
    ImRect_Floor(m_CurrentPin->m_Bounds);
    m_ResolvePinRect     = false;
}

void ed::NodeBuilder::PinPivotRect(const ImVec2& a, const ImVec2& b)
{
    IM_ASSERT(nullptr != m_CurrentPin);

    m_CurrentPin->m_Pivot = ImRect(a, b);
    m_ResolvePivot      = false;
}

void ed::NodeBuilder::PinPivotSize(const ImVec2& size)
{
    IM_ASSERT(nullptr != m_CurrentPin);

    m_PivotSize    = size;
    m_ResolvePivot = true;
}

void ed::NodeBuilder::PinPivotScale(const ImVec2& scale)
{
    IM_ASSERT(nullptr != m_CurrentPin);

    m_PivotScale   = scale;
    m_ResolvePivot = true;
}

void ed::NodeBuilder::PinPivotAlignment(const ImVec2& alignment)
{
    IM_ASSERT(nullptr != m_CurrentPin);

    m_PivotAlignment = alignment;
    m_ResolvePivot   = true;
}

ImDrawList* ed::NodeBuilder::GetUserBackgroundDrawList() const
{
    return GetUserBackgroundDrawList(m_CurrentNode);
}

ImDrawList* ed::NodeBuilder::GetUserBackgroundDrawList(Node* node) const
{
    if (node && node->m_IsLive)
    {
        auto drawList = Editor->GetDrawList();
        drawList->ChannelsSetCurrent(node->m_Channel + c_NodeUserBackgroundChannel);
        return drawList;
    }
    else
        return nullptr;
}




//------------------------------------------------------------------------------
//
// Style
//
//------------------------------------------------------------------------------
void ed::Style::PushColor(StyleColor colorIndex, const ImVec4& color)
{
    ColorModifier modifier;
    modifier.Index = colorIndex;
    modifier.Value = Colors[colorIndex];
    m_ColorStack.push_back(modifier);
    Colors[colorIndex] = color;
}

void ed::Style::PopColor(int count)
{
    while (count > 0)
    {
        auto& modifier = m_ColorStack.back();
        Colors[modifier.Index] = modifier.Value;
        m_ColorStack.pop_back();
        --count;
    }
}

void ed::Style::PushVar(StyleVar varIndex, float value)
{
    auto* var = GetVarFloatAddr(varIndex);
    IM_ASSERT(var != nullptr);
    VarModifier modifier;
    modifier.Index = varIndex;
    modifier.Value = ImVec4(*var, 0, 0, 0);
    *var = value;
    m_VarStack.push_back(modifier);
}

void ed::Style::PushVar(StyleVar varIndex, const ImVec2& value)
{
    auto* var = GetVarVec2Addr(varIndex);
    IM_ASSERT(var != nullptr);
    VarModifier modifier;
    modifier.Index = varIndex;
    modifier.Value = ImVec4(var->x, var->y, 0, 0);
    *var = value;
    m_VarStack.push_back(modifier);
}

void ed::Style::PushVar(StyleVar varIndex, const ImVec4& value)
{
    auto* var = GetVarVec4Addr(varIndex);
    IM_ASSERT(var != nullptr);
    VarModifier modifier;
    modifier.Index = varIndex;
    modifier.Value = *var;
    *var = value;
    m_VarStack.push_back(modifier);
}

void ed::Style::PopVar(int count)
{
    while (count > 0)
    {
        auto& modifier = m_VarStack.back();
        if (auto floatValue = GetVarFloatAddr(modifier.Index))
            *floatValue = modifier.Value.x;
        else if (auto vec2Value = GetVarVec2Addr(modifier.Index))
            *vec2Value = ImVec2(modifier.Value.x, modifier.Value.y);
        else if (auto vec4Value = GetVarVec4Addr(modifier.Index))
            *vec4Value = modifier.Value;
        m_VarStack.pop_back();
        --count;
    }
}

const char* ed::Style::GetColorName(StyleColor colorIndex) const
{
    switch (colorIndex)
    {
        case StyleColor_Bg: return "Bg";
        case StyleColor_Grid: return "Grid";
        case StyleColor_NodeBg: return "NodeBg";
        case StyleColor_NodeBorder: return "NodeBorder";
        case StyleColor_HovNodeBorder: return "HoveredNodeBorder";
        case StyleColor_SelNodeBorder: return "SelNodeBorder";
        case StyleColor_NodeSelRect: return "NodeSelRect";
        case StyleColor_NodeSelRectBorder: return "NodeSelRectBorder";
        case StyleColor_HovLinkBorder: return "HoveredLinkBorder";
        case StyleColor_SelLinkBorder: return "SelLinkBorder";
        case StyleColor_HighlightLinkBorder: return "HighlightLinkBorder";
        case StyleColor_LinkSelRect: return "LinkSelRect";
        case StyleColor_LinkSelRectBorder: return "LinkSelRectBorder";
        case StyleColor_PinRect: return "PinRect";
        case StyleColor_PinRectBorder: return "PinRectBorder";
        case StyleColor_Flow: return "Flow";
        case StyleColor_FlowMarker: return "FlowMarker";
        case StyleColor_LinkLabelBg: return "LinkLabelBg";
        case StyleColor_LinkLabelBorder: return "LinkLabelBorder";
        case StyleColor_LinkLabelText: return "LinkLabelText";
        case StyleColor_LinkLabelHoverBg: return "LinkLabelHoverBg";
        case StyleColor_LinkLabelHoverBorder: return "LinkLabelHoverBorder";
        case StyleColor_WaypointHandle: return "WaypointHandle";
        case StyleColor_WaypointHandleBorder: return "WaypointHandleBorder";
        case StyleColor_WaypointHandleHover: return "WaypointHandleHover";
        case StyleColor_WaypointHandleSelected: return "WaypointHandleSelected";
        case StyleColor_Count: break;
    }

    IM_ASSERT(0);
    return "Unknown";
}

float* ed::Style::GetVarFloatAddr(StyleVar idx)
{
    switch (idx)
    {
        case StyleVar_NodeRounding:             return &NodeRounding;
        case StyleVar_NodeBorderWidth:          return &NodeBorderWidth;
        case StyleVar_HoveredNodeBorderWidth:   return &HoveredNodeBorderWidth;
        case StyleVar_SelectedNodeBorderWidth:  return &SelectedNodeBorderWidth;
        case StyleVar_PinRounding:              return &PinRounding;
        case StyleVar_PinBorderWidth:           return &PinBorderWidth;
        case StyleVar_LinkStrength:             return &LinkStrength;
        case StyleVar_ScrollDuration:           return &ScrollDuration;
        case StyleVar_FlowMarkerDistance:       return &FlowMarkerDistance;
        case StyleVar_FlowSpeed:                return &FlowSpeed;
        case StyleVar_FlowDuration:             return &FlowDuration;
        case StyleVar_PinCorners:               return &PinCorners;
        case StyleVar_PinRadius:                return &PinRadius;
        case StyleVar_PinArrowSize:             return &PinArrowSize;
        case StyleVar_PinArrowWidth:            return &PinArrowWidth;
        case StyleVar_HighlightConnectedLinks:  return &HighlightConnectedLinks;
        case StyleVar_SnapLinkToPinDir:         return &SnapLinkToPinDir;
        case StyleVar_HoveredNodeBorderOffset:  return &HoverNodeBorderOffset;
        case StyleVar_SelectedNodeBorderOffset: return &SelectedNodeBorderOffset;
        default:                                return nullptr;
    }
}

ImVec2* ed::Style::GetVarVec2Addr(StyleVar idx)
{
    switch (idx)
    {
        case StyleVar_SourceDirection:  return &SourceDirection;
        case StyleVar_TargetDirection:  return &TargetDirection;
        case StyleVar_PivotAlignment:   return &PivotAlignment;
        case StyleVar_PivotSize:        return &PivotSize;
        case StyleVar_PivotScale:       return &PivotScale;
        default:                        return nullptr;
    }
}

ImVec4* ed::Style::GetVarVec4Addr(StyleVar idx)
{
    switch (idx)
    {
        case StyleVar_NodePadding:  return &NodePadding;
        default:                    return nullptr;
    }
}




//------------------------------------------------------------------------------
//
// Config
//
//------------------------------------------------------------------------------
ed::Config::Config(const ax::NodeEditor::Config* config)
{
    if (config)
        *static_cast<ax::NodeEditor::Config*>(this) = *config;
}

void ed::SelectAction::Reset()
{
    m_IsActive = false;
    m_SelectLinkMode = false;
    m_CommitSelection = false;
    m_StartPoint = ImVec2(0, 0);
    m_EndPoint = ImVec2(0, 0);
    m_CandidateObjects.clear();
    m_SelectedObjectsAtStart.clear();
    m_Animation.Stop();
}

void ed::ContextMenuAction::Reset()
{
    m_CandidateMenu = None;
    m_CurrentMenu = None;
    m_ContextId = ObjectId::Invalid;
    m_CandidateWaypoint = WaypointRef{};
    m_CurrentWaypoint = WaypointRef{};
    m_LinkClickPos = ImVec2(0, 0);
    m_LinkInsertIndex = -1;
}

void ed::CreateItemAction::Reset()
{
    m_InActive = false;
    m_NextStage = None;
    m_CurrentStage = None;
    m_ItemType = NoItem;
    m_UserAction = Unknown;
    m_LinkStart = nullptr;
    m_LinkEnd = nullptr;
    m_IsActive = false;
    m_DraggedPin = nullptr;
    m_LastChannel = -1;
}

void ed::DeleteItemsAction::Reset()
{
    m_IsActive = false;
    m_InInteraction = false;
    m_ManuallyDeletedObjects.clear();
    m_CurrentItemType = Unknown;
    m_UserAction = Undetermined;
    m_CandidateObjects.clear();
    m_CandidateItemIndex = -1;
}

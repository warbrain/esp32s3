#pragma once

#include <windows.h>

#include <algorithm>
#include <optional>

namespace hmi::app::detail
{
inline constexpr int meter_width = 242;
inline constexpr int meter_height = 46;
inline constexpr int transcript_width = 438;
inline constexpr int transcript_height = 116;

struct CaptureHudPlacement
{
    POINT position;
    SIZE size;
    bool slim;
    bool show_text;
};

inline bool fits_below_input(const RECT &anchor, const RECT &work, LONG height, LONG gap) noexcept
{
    return anchor.bottom <= work.bottom - 2 * gap - height;
}

inline bool position_beside_input(const RECT &anchor, const RECT &work, SIZE size, LONG gap, POINT &result) noexcept
{
    const LONG left = work.left + gap, right = work.right - gap - size.cx;
    const LONG top = work.top + gap, bottom = work.bottom - gap - size.cy;
    if (left > right || top > bottom) return false;

    const LONG x = std::clamp(anchor.left, left, right);
    if (fits_below_input(anchor, work, size.cy, gap))
        result = {x, std::max(top, anchor.bottom + gap)};
    else if (anchor.top - gap - size.cy >= top)
        result = {x, std::min(bottom, anchor.top - gap - size.cy)};
    else if (anchor.right + gap <= right)
        result = {std::max(left, anchor.right + gap), std::clamp(anchor.top, top, bottom)};
    else if (anchor.left - gap - size.cx >= left)
        result = {std::min(right, anchor.left - gap - size.cx), std::clamp(anchor.top, top, bottom)};
    else
        return false;
    return true;
}

inline std::optional<CaptureHudPlacement> capture_hud_placement(const std::optional<RECT> &anchor,
    const RECT &foreground, const RECT &work, int dpi, bool capturing, bool has_text,
    bool window_preview = false) noexcept
{
    const auto px = [dpi](int value) { return MulDiv(value, dpi, USER_DEFAULT_SCREEN_DPI); };
    constexpr int min_transcript_width = 280;
    constexpr int compact_meter_height = 28;
    const int full_text_height = capturing ? transcript_height : 84;
    const int compact_text_height = capturing ? 48 : 34;
    RECT visible{};
    if (anchor && (capturing || has_text) && IntersectRect(&visible, &*anchor, &work))
    {
        const LONG width = std::min(static_cast<LONG>(px(has_text ? transcript_width : meter_width)),
            work.right - work.left - px(24));
        if (width >= px(has_text ? min_transcript_width : meter_width))
        {
            const SIZE full{width, px(has_text ? full_text_height : meter_height)};
            const SIZE compact{width, px(has_text ? compact_text_height : compact_meter_height)};
            const bool prefer_compact = !fits_below_input(visible, work, full.cy, px(8)) &&
                fits_below_input(visible, work, compact.cy, px(6));
            POINT position{};
            if (!prefer_compact && position_beside_input(visible, work, full, px(8), position))
                return CaptureHudPlacement{position, full, false, has_text};
            if (position_beside_input(visible, work, compact, px(6), position))
                return CaptureHudPlacement{position, compact, true, has_text};
        }
    }

    // A verified focus can lack editor bounds. Keep that card inside the visible app.
    if (!IntersectRect(&visible, &foreground, &work)) return std::nullopt;
    const LONG gap = px(8);
    const LONG available_width = visible.right - visible.left - 2 * gap;
    const LONG available_height = visible.bottom - visible.top - 2 * gap;
    const bool show_text = window_preview && has_text && available_width >= px(min_transcript_width) &&
        available_height >= px(compact_text_height);
    if ((!capturing && !show_text) || available_width < px(144) || available_height < px(compact_meter_height))
        return std::nullopt;
    const int height = show_text ? full_text_height : meter_height;
    const bool slim = available_height < px(height);
    const int slim_height = show_text ? compact_text_height : compact_meter_height;
    const SIZE size{std::min(static_cast<LONG>(px(show_text ? transcript_width : meter_width)), available_width),
        px(slim ? slim_height : height)};
    return CaptureHudPlacement{{visible.left + (visible.right - visible.left - size.cx) / 2,
        visible.bottom - gap - size.cy}, size, slim, show_text};
}
}

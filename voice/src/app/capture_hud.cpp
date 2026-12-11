#include "app/capture_hud.hpp"
#include "app/capture_anchor.hpp"
#include "app/capture_hud_layout.hpp"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cwchar>
#include <iterator>
#include <new>
#include <optional>
#include <string>
#include <string_view>

namespace hmi::app
{
namespace
{
constexpr wchar_t window_class[] = L"S3Voice.CaptureHud";
constexpr int transcript_top = 48;
constexpr int slim_transcript_top = 24;

bool capture_phase(CaptureHudPhase phase) noexcept
{
    switch (phase)
    {
    case CaptureHudPhase::Listening:
    case CaptureHudPhase::Recognizing:
    case CaptureHudPhase::Streaming:
    case CaptureHudPhase::CapturingForFinal:
        return true;
    default:
        return false;
    }
}

float meter_center(float scale, bool slim) noexcept
{
    return (slim ? 13.0f : 22.5f) * scale;
}

std::uint8_t display_excursion(float sample) noexcept
{
    if (!std::isfinite(sample)) return 0;
    // A fixed soft knee makes quiet microphone peaks visible without
    // automatically amplifying the background between words.
    const float amplitude = std::max(0.0f, std::min(sample, 1.0f) - 0.0015f);
    return static_cast<std::uint8_t>(64.0f * amplitude / (amplitude + 0.014f) + 0.5f);
}

struct WaveformSpan
{
    std::uint8_t above = 0;
    std::uint8_t below = 0;

    bool operator==(const WaveformSpan &) const = default;
};

using Waveform = std::array<WaveformSpan, capture_waveform_bins>;

Waveform meter_spans(const CaptureHudState &state) noexcept
{
    Waveform waveform{};
    const auto count = std::min(state.waveform_count, waveform.size());
    const auto offset = waveform.size() - count;
    for (std::size_t bin = 0; bin < count; ++bin)
        waveform[offset + bin] = {display_excursion(state.waveform[bin].maximum),
                                 display_excursion(-state.waveform[bin].minimum)};
    return waveform;
}

class DpiScope
{
public:
    explicit DpiScope(DPI_AWARENESS_CONTEXT context) : previous_(SetThreadDpiAwarenessContext(context)) {}
    ~DpiScope() { if (previous_) SetThreadDpiAwarenessContext(previous_); }
    DpiScope(const DpiScope &) = delete;
    DpiScope &operator=(const DpiScope &) = delete;

private:
    DPI_AWARENESS_CONTEXT previous_;
};

LRESULT CALLBACK hud_window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam)
{
    if (message == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (message == WM_NCHITTEST) return HTTRANSPARENT;
    if (message == WM_ERASEBKGND) return 1;
    return DefWindowProcW(window, message, wparam, lparam);
}

bool focus_matches(HWND foreground, HWND focus, unsigned long expected_pid, GUITHREADINFO *details = nullptr) noexcept
{
    if (!foreground || !expected_pid || GetForegroundWindow() != foreground || IsIconic(foreground) ||
        foreground == GetShellWindow() || !IsWindowVisible(foreground)) return false;
    DWORD pid = 0;
    const DWORD thread = GetWindowThreadProcessId(foreground, &pid);
    if (pid != expected_pid) return false;
    constexpr DWORD popup_mode = GUI_INMENUMODE | GUI_SYSTEMMENUMODE | GUI_POPUPMENUMODE | GUI_INMOVESIZE;
    GUITHREADINFO info{};
    info.cbSize = sizeof(info);
    if (!thread || !GetGUIThreadInfo(thread, &info) || (focus && info.hwndFocus != focus) ||
        (info.flags & popup_mode) != 0) return false;
    if (info.hwndFocus && (!IsWindowVisible(info.hwndFocus) ||
        (info.hwndFocus != foreground && !IsChild(foreground, info.hwndFocus)))) return false;
    if (details) *details = info;
    return true;
}

enum class NativeEdit { None, Edit, Scintilla };

NativeEdit native_edit(HWND focus) noexcept
{
    wchar_t name[40]{};
    if (!GetClassNameW(focus, name, static_cast<int>(std::size(name)))) return NativeEdit::None;
    if (_wcsicmp(name, L"Scintilla") == 0) return NativeEdit::Scintilla;
    if (_wcsicmp(name, L"Edit") == 0 || _wcsnicmp(name, L"RichEdit", 8) == 0) return NativeEdit::Edit;
    return NativeEdit::None;
}

std::optional<RECT> visible_anchor(RECT bounds, const RECT &foreground, bool caret) noexcept
{
    if (bounds.right < bounds.left || bounds.bottom <= bounds.top) return std::nullopt;
    if (caret && bounds.right == bounds.left)
    {
        if (bounds.left < foreground.left || bounds.left >= foreground.right) return std::nullopt;
        bounds.right = bounds.left + 1;
    }
    RECT visible{};
    if (!IntersectRect(&visible, &bounds, &foreground)) return std::nullopt;
    return visible;
}

std::optional<RECT> native_caret(const GUITHREADINFO &info, HWND focus, const RECT &foreground) noexcept
{
    const HWND caret = info.hwndCaret;
    if (!caret || (caret != focus && !IsChild(focus, caret)) ||
        info.rcCaret.bottom <= info.rcCaret.top) return std::nullopt;

    POINT top_left{info.rcCaret.left, info.rcCaret.top};
    POINT bottom_right{info.rcCaret.right, info.rcCaret.bottom};
    {
        // GUITHREADINFO supplies the caret in its owner's logical client coordinates.
        const DpiScope dpi(GetWindowDpiAwarenessContext(caret));
        if (!ClientToScreen(caret, &top_left) || !ClientToScreen(caret, &bottom_right)) return std::nullopt;
    }
    if (!LogicalToPhysicalPointForPerMonitorDPI(caret, &top_left) ||
        !LogicalToPhysicalPointForPerMonitorDPI(caret, &bottom_right)) return std::nullopt;
    return visible_anchor({top_left.x, top_left.y, bottom_right.x, bottom_right.y}, foreground, true);
}

std::optional<RECT> observed_anchor(const CaptureAnchorObservation &observation, HWND focus,
                                    NativeEdit edit, const RECT &foreground) noexcept
{
    if (observation.anchor)
    {
        const auto &value = *observation.anchor;
        if (const auto bounds = visible_anchor({value.left, value.top, value.right, value.bottom}, foreground, value.caret))
            return bounds;
    }
    RECT bounds{};
    if (edit != NativeEdit::None && GetWindowRect(focus, &bounds))
        return visible_anchor(bounds, foreground, false);
    return std::nullopt;
}

struct Surface
{
    HDC dc = nullptr;
    HBITMAP bitmap = nullptr;
    HGDIOBJ old_bitmap = nullptr;
    std::uint32_t *pixels = nullptr;
    SIZE size{};

    std::size_t count() const noexcept
    {
        return static_cast<std::size_t>(size.cx) * static_cast<std::size_t>(size.cy);
    }

    void clear() noexcept { std::fill_n(pixels, count(), 0); }

    ~Surface()
    {
        if (old_bitmap) SelectObject(dc, old_bitmap);
        if (bitmap) DeleteObject(bitmap);
        if (dc) DeleteDC(dc);
    }

    bool resize(SIZE wanted) noexcept
    {
        if (bitmap && size.cx == wanted.cx && size.cy == wanted.cy) return true;
        if (!dc) dc = CreateCompatibleDC(nullptr);
        if (!dc) return false;
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = wanted.cx;
        info.bmiHeader.biHeight = -wanted.cy;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void *data = nullptr;
        HBITMAP next = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &data, nullptr, 0);
        if (!next) return false;
        const auto previous = SelectObject(dc, next);
        if (!previous || previous == HGDI_ERROR)
        {
            DeleteObject(next);
            return false;
        }
        if (!old_bitmap) old_bitmap = previous;
        if (bitmap) DeleteObject(bitmap);
        bitmap = next;
        pixels = static_cast<std::uint32_t *>(data);
        size = wanted;
        return true;
    }

    void blend(LONG col, LONG row, std::uint32_t rgb, unsigned alpha) noexcept
    {
        auto &pixel = pixels[static_cast<std::size_t>(row) * static_cast<std::size_t>(size.cx) +
            static_cast<std::size_t>(col)];
        if (alpha == 255)
        {
            pixel = 0xff000000u | rgb;
            return;
        }
        unsigned blended = (alpha + (pixel >> 24) * (255 - alpha) / 255) << 24;
        for (unsigned shift : {0u, 8u, 16u})
        {
            const auto source = (rgb >> shift) & 255u;
            const auto destination = (pixel >> shift) & 255u;
            blended |= ((source * alpha + destination * (255 - alpha)) / 255) << shift;
        }
        pixel = blended;
    }

    void rounded(float x, float y, float width, float height, float radius, std::uint32_t rgb, unsigned opacity) noexcept
    {
        const auto right = x + width;
        const auto bottom = y + height;
        const LONG left_px = std::max(0L, static_cast<LONG>(std::floor(x)));
        const LONG top_px = std::max(0L, static_cast<LONG>(std::floor(y)));
        const LONG right_px = std::min(size.cx, static_cast<LONG>(std::ceil(right)));
        const LONG bottom_px = std::min(size.cy, static_cast<LONG>(std::ceil(bottom)));
        const float solid_radius = radius - 0.5f;
        const float edge_radius = radius + 0.5f;
        for (LONG row = top_px; row < bottom_px; ++row)
        {
            const float cy = static_cast<float>(row) + 0.5f;
            const float dy = std::max({0.0f, y + radius - cy, cy - (bottom - radius)});
            for (LONG col = left_px; col < right_px; ++col)
            {
                const float cx = static_cast<float>(col) + 0.5f;
                const float dx = std::max({0.0f, x + radius - cx, cx - (right - radius)});
                const float distance_squared = dx * dx + dy * dy;
                if (solid_radius >= 0.0f && distance_squared <= solid_radius * solid_radius)
                    blend(col, row, rgb, opacity);
                else if (distance_squared < edge_radius * edge_radius)
                    blend(col, row, rgb, static_cast<unsigned>(
                        (edge_radius - std::sqrt(distance_squared)) * static_cast<float>(opacity) + 0.5f));
            }
        }
    }

    void microphone(float scale, bool slim) noexcept
    {
        constexpr std::uint32_t color = 0x1E54A5;
        const float center_x = (slim ? 21.0f : 29.0f) * scale;
        const float center_y = meter_center(scale, slim);
        const float radius_bg = (slim ? 10.0f : 15.0f) * scale;
        rounded(center_x - radius_bg, center_y - radius_bg, 2 * radius_bg, 2 * radius_bg,
            radius_bg, 0xEDF4FE, 255);

        if (slim) scale *= 0.8f;
        const float x = center_x - 17.5f * scale, y = center_y - 17.0f * scale;
        rounded(x + 14.5f * scale, y + 8.0f * scale, 6.0f * scale, 11.0f * scale, 3.0f * scale, color, 255);
        rounded(x + 16.6f * scale, y + 22.0f * scale, 1.8f * scale, 4.4f * scale, 0.9f * scale, color, 255);
        rounded(x + 14.0f * scale, y + 25.2f * scale, 7.0f * scale, 1.8f * scale, 0.9f * scale, color, 255);

        // The U-shaped holder is a lower semicircle with rounded endpoints.
        const float cx = x + 17.5f * scale, cy = y + 16.8f * scale, radius = 5.5f * scale;
        for (LONG row = static_cast<LONG>(cy); row < static_cast<LONG>(std::ceil(y + 24.0f * scale)); ++row)
        {
            for (LONG col = static_cast<LONG>(x + 10.0f * scale); col < static_cast<LONG>(std::ceil(x + 25.0f * scale)); ++col)
            {
                const float dx = static_cast<float>(col) + 0.5f - cx;
                const float dy = std::max(0.0f, static_cast<float>(row) + 0.5f - cy);
                const float edge = std::abs(std::sqrt(dx * dx + dy * dy) - radius);
                const float coverage = std::clamp(0.9f * scale + 0.5f - edge, 0.0f, 1.0f);
                blend(col, row, color, static_cast<unsigned>(coverage * 255.0f + 0.5f));
            }
        }
        rounded(x + 11.1f * scale, y + 15.8f * scale, 1.8f * scale, 2.0f * scale, 0.9f * scale, color, 255);
        rounded(x + 22.1f * scale, y + 15.8f * scale, 1.8f * scale, 2.0f * scale, 0.9f * scale, color, 255);
    }

    void draw_card(bool capturing, float scale, bool slim) noexcept
    {
        clear();
        const float width = static_cast<float>(size.cx);
        const float height = static_cast<float>(size.cy);
        const float radius = std::min(17.0f * scale, height / 2);
        rounded(0, scale, width, height - scale, radius, 0x63758D, 34);
        rounded(scale, 0, width - 2 * scale, height - 2 * scale, radius - scale, 0xB9C9DD, 180);
        rounded(2 * scale, scale, width - 4 * scale, height - 4 * scale, radius - 2 * scale, 0xFEFEFF, 248);
        if (capturing) microphone(scale, slim);
    }

    void draw_wave(const Waveform &waveform, float scale, bool slim) noexcept
    {
        const float center_y = meter_center(scale, slim);
        const float max_extent = (slim ? 9.5f : 18.0f) * scale;
        const float minimum_height = (slim ? 1.5f : 2.0f) * scale;
        const float left = (slim ? 39.0f : 54.0f) * scale;
        const float available = static_cast<float>(size.cx) - left - (slim ? 13.0f : 19.0f) * scale;
        const float stride = available / static_cast<float>(waveform.size());
        const float width = std::min(5.0f * scale, stride * 0.67f);
        for (std::size_t bar = 0; bar < waveform.size(); ++bar)
        {
            const auto bin = waveform[bar];
            const float above = static_cast<float>(bin.above) * (max_extent / 64.0f);
            const float below = static_cast<float>(bin.below) * (max_extent / 64.0f);
            const bool quiet = above + below < minimum_height;
            const float height = quiet ? minimum_height : above + below;
            const float top = center_y - (quiet ? height / 2 : above);
            const float x = left + stride * static_cast<float>(bar) + (stride - width) / 2;
            const float bar_width = quiet ? std::min(width, minimum_height) : width;
            rounded(x + (width - bar_width) / 2, top, bar_width, height, std::min(bar_width, height) / 2,
                quiet ? 0xA5BBD6 : 0x2169CE, quiet ? 205u : 160u + static_cast<unsigned>(bar) * 3u);
        }
    }
};

std::wstring display_text(std::string_view utf8)
{
    if (utf8.size() > 4096)
    {
        utf8.remove_prefix(utf8.size() - 4096);
        while (!utf8.empty() && (static_cast<unsigned char>(utf8.front()) & 0xC0u) == 0x80u)
            utf8.remove_prefix(1);
    }
    if (utf8.empty()) return {};
    const auto bytes = static_cast<int>(utf8.size());
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), bytes, nullptr, 0);
    if (count <= 0) return {};
    std::wstring text(static_cast<std::size_t>(count), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), bytes, text.data(), count);
    for (auto &character : text)
        if (character < L' ' || character == L'\u2028' || character == L'\u2029') character = L' ';
    const auto first = text.find_first_not_of(L' ');
    if (first == std::wstring::npos) return {};
    return text.substr(first, text.find_last_not_of(L' ') - first + 1);
}

std::wstring recent_lines(HDC dc, const std::wstring &text, const RECT &bounds, UINT format)
{
    const auto fits = [dc, &bounds, format](std::wstring_view value) {
        RECT measured{0, 0, bounds.right - bounds.left, 0};
        const auto height = DrawTextW(dc, value.data(), static_cast<int>(value.size()), &measured,
            format | DT_CALCRECT);
        // Every suffix has the same line height in compact mode. Trimming the
        // text will only make it narrower, so measure that constraint alone.
        return ((format & DT_SINGLELINE) != 0 || height <= bounds.bottom - bounds.top) &&
            measured.right <= bounds.right - bounds.left;
    };
    if (fits(text)) return text;

    // Keep recent words on screen as the recognizer revises and extends a draft.
    std::size_t first = 1, last = text.size();
    const auto with_ellipsis = [&text](std::size_t offset) {
        while (offset < text.size() && text[offset] >= 0xDC00 && text[offset] <= 0xDFFF) ++offset;
        std::wstring result(L"…");
        result.append(text, offset, std::wstring::npos);
        return result;
    };
    while (first < last)
    {
        const auto middle = first + (last - first) / 2;
        if (fits(with_ellipsis(middle))) last = middle;
        else first = middle + 1;
    }
    return with_ellipsis(first);
}

struct TextRaster
{
    Surface mask;
    HFONT font = nullptr;
    int dpi = 0;
    bool slim = false;

    ~TextRaster() { if (font) DeleteObject(font); }

    bool prepare(SIZE size, int wanted_dpi, bool wanted_slim) noexcept
    {
        if (!mask.resize(size)) return false;
        if (dpi == wanted_dpi && slim == wanted_slim) return true;
        const HFONT next = CreateFontW(-MulDiv(wanted_slim ? 16 : 20, wanted_dpi, USER_DEFAULT_SCREEN_DPI),
            0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
            CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
        if (!next) return false;
        if (font) DeleteObject(font);
        font = next;
        dpi = wanted_dpi;
        slim = wanted_slim;
        return true;
    }

    void draw(Surface &canvas, bool capturing, const std::wstring &text)
    {
        const auto px = [this](int value) { return MulDiv(value, dpi, USER_DEFAULT_SCREEN_DPI); };
        mask.clear();
        SetBkMode(mask.dc, TRANSPARENT);
        SetTextColor(mask.dc, RGB(255, 255, 255));
        const auto old = SelectObject(mask.dc, font);
        const LONG margin = px(slim ? 17 : 22);
        const LONG top = px(capturing ? (slim ? slim_transcript_top : transcript_top) : (slim ? 2 : 15));
        RECT body{margin, top, canvas.size.cx - margin, canvas.size.cy - px(slim ? 2 : 12)};
        TEXTMETRICW metrics{};
        if (!slim && GetTextMetricsW(mask.dc, &metrics))
            body.bottom = std::min(body.bottom, body.top + 2 * metrics.tmHeight);
        const UINT format = DT_NOPREFIX | (slim ? DT_SINGLELINE : DT_WORDBREAK | DT_EDITCONTROL);
        const auto display = recent_lines(mask.dc, text, body, format);
        DrawTextW(mask.dc, display.data(), static_cast<int>(display.size()), &body,
            format | DT_END_ELLIPSIS | (slim ? DT_VCENTER : 0));
        SelectObject(mask.dc, old);
        GdiFlush();

        // Legacy GDI writes RGB glyph coverage but does not preserve layer alpha.
        for (LONG y = top; y < body.bottom; ++y)
        {
            const auto *row = mask.pixels + static_cast<std::size_t>(y) * static_cast<std::size_t>(mask.size.cx);
            for (LONG x = body.left; x < body.right; ++x)
                if (const auto coverage = row[x] & 255u) canvas.blend(x, y, 0x121821, coverage);
        }
    }
};
}

struct CaptureHud::Impl
{
    HWND window = nullptr;
    CaptureAnchorObserver automation;
    Surface surface;
    Surface background;
    TextRaster typography;
    std::string transcript_key;
    std::wstring transcript;
    int painted_dpi = 0;
    POINT painted_position{};
    Waveform painted_waveform{};
    std::uint64_t suppressed_request = 0;
    bool painted_card = false;
    bool painted_capturing = false;
    bool painted_text = false;
    bool painted_slim = false;
    bool visible = false;

    ~Impl() { if (window) DestroyWindow(window); }

    bool create(const RECT &where) noexcept
    {
        const HINSTANCE instance = GetModuleHandleW(nullptr);
        WNDCLASSW type{};
        type.hInstance = instance;
        type.lpfnWndProc = hud_window_proc;
        type.lpszClassName = window_class;
        if (!RegisterClassW(&type) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
        constexpr DWORD style = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST;
        window = CreateWindowExW(style, window_class, L"语音转写", WS_POPUP, where.left, where.top,
                                detail::meter_width, detail::meter_height, nullptr, nullptr, instance, nullptr);
        return window != nullptr;
    }

    void pump() const noexcept
    {
        if (!window) return;
        MSG message{};
        for (unsigned i = 0; i < 16 && PeekMessageW(&message, window, 0, 0, PM_REMOVE); ++i)
        {
            if (message.message == WM_QUIT)
            {
                PostQuitMessage(static_cast<int>(message.wParam));
                break;
            }
            DispatchMessageW(&message);
        }
    }

    void hide() noexcept
    {
        if (visible) ShowWindow(window, SW_HIDE);
        visible = false;
        painted_card = false;
        transcript_key.clear();
        transcript.clear();
    }

    void reject(std::uint64_t request) noexcept
    {
        if (request != 0) suppressed_request = request;
        hide();
    }

    void present(const CaptureHudState &state, HWND foreground, HWND focus, const RECT &foreground_bounds,
                 const std::optional<RECT> &anchor, bool window_preview)
    {
        const HMONITOR monitor = MonitorFromRect(anchor ? &*anchor : &foreground_bounds, MONITOR_DEFAULTTONULL);
        MONITORINFO monitor_info{};
        monitor_info.cbSize = sizeof(monitor_info);
        if (!GetMonitorInfoW(monitor, &monitor_info) || (!window && !create(monitor_info.rcWork)))
        {
            hide();
            return;
        }
        const auto window_dpi = static_cast<int>(GetDpiForWindow(window));
        const int dpi = window_dpi > 0 ? window_dpi : USER_DEFAULT_SCREEN_DPI;
        const std::string_view caption = anchor || window_preview ? std::string_view(state.transcript) : std::string_view{};
        const bool text_changed = transcript_key != caption;
        if (text_changed)
        {
            transcript_key.assign(caption);
            transcript = display_text(transcript_key);
        }
        const bool capturing = capture_phase(state.phase);
        const auto placement = detail::capture_hud_placement(anchor, foreground_bounds, monitor_info.rcWork,
            dpi, capturing, !transcript.empty(), window_preview);
        if (!placement)
        {
            hide();
            return;
        }
        auto [point, size, slim, has_text] = *placement;

        const float scale = static_cast<float>(dpi) / USER_DEFAULT_SCREEN_DPI;
        const bool refresh_card = !painted_card || (text_changed && has_text) || painted_text != has_text ||
            painted_slim != slim || painted_capturing != capturing || painted_dpi != dpi ||
            background.size.cx != size.cx || background.size.cy != size.cy;
        if (refresh_card)
        {
            if (!background.resize(size) || (has_text && !typography.prepare(size, dpi, slim)))
            {
                hide();
                return;
            }
            background.draw_card(capturing, scale, slim);
            if (has_text) typography.draw(background, capturing, transcript);
            painted_card = true;
            painted_capturing = capturing;
            painted_dpi = dpi;
            painted_text = has_text;
            painted_slim = slim;
        }
        const auto waveform = capturing ? meter_spans(state) : Waveform{};
        if (visible && !refresh_card && (!capturing || waveform == painted_waveform))
        {
            if (point.x == painted_position.x && point.y == painted_position.y) return;
            if (!focus_matches(foreground, focus, state.pid))
            {
                reject(state.request_id);
                return;
            }
            // Moving the existing layer needs no canvas copy or waveform redraw.
            constexpr UINT move_flags = SWP_NOACTIVATE | SWP_NOSIZE | SWP_NOZORDER;
            if (SetWindowPos(window, nullptr, point.x, point.y, 0, 0, move_flags))
            {
                painted_position = point;
                return;
            }
        }
        if (!surface.resize(size))
        {
            hide();
            return;
        }
        std::copy_n(background.pixels, background.count(), surface.pixels);
        if (capturing) surface.draw_wave(waveform, scale, slim);
        if (!focus_matches(foreground, focus, state.pid))
        {
            reject(state.request_id);
            return;
        }

        POINT source{};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        if (!UpdateLayeredWindow(window, nullptr, &point, &size, surface.dc, &source, 0, &blend, ULW_ALPHA))
        {
            hide();
            return;
        }
        painted_position = point;
        painted_waveform = waveform;
        if (!visible)
            visible = SetWindowPos(window, HWND_TOPMOST, 0, 0, 0, 0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW) != FALSE;
    }
};

CaptureHud::CaptureHud() noexcept = default;
CaptureHud::~CaptureHud() = default;

void CaptureHud::update(const CaptureHudState &state) noexcept
{
    const DpiScope dpi(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    if (impl_) impl_->pump();
    if (state.phase == CaptureHudPhase::Hidden ||
        (impl_ && state.request_id != 0 && impl_->suppressed_request == state.request_id))
    {
        if (impl_) impl_->hide();
        return;
    }
    try
    {
        if (!impl_) impl_.reset(new (std::nothrow) Impl);
        if (!impl_) return;
        const auto foreground = reinterpret_cast<HWND>(state.foreground);
        const auto focus = reinterpret_cast<HWND>(state.focus);
        GUITHREADINFO info{};
        if (!focus_matches(foreground, focus, state.pid, &info))
        {
            impl_->reject(state.request_id);
            return;
        }
        const HWND control = info.hwndFocus ? info.hwndFocus : foreground;
        const auto edit = native_edit(control);
        const auto control_styles = edit == NativeEdit::Edit ? (WS_DISABLED | ES_READONLY | ES_PASSWORD) : WS_DISABLED;
        if ((GetWindowLongPtrW(control, GWL_STYLE) & control_styles) != 0)
        {
            impl_->reject(state.request_id);
            return;
        }
        RECT foreground_bounds{};
        if (!GetWindowRect(foreground, &foreground_bounds))
        {
            impl_->hide();
            return;
        }
        auto anchor = focus ? native_caret(info, focus, foreground_bounds) : std::nullopt;
        bool window_preview = false;
        if (!anchor && focus)
        {
            const auto observation = impl_->automation.poll(state);
            if (observation.rejected)
            {
                impl_->reject(state.request_id);
                return;
            }
            anchor = observed_anchor(observation, focus, edit, foreground_bounds);
            window_preview = observation.window_preview;
        }
        impl_->present(state, foreground, focus, foreground_bounds, anchor, window_preview);
    }
    catch (...) { if (impl_) impl_->hide(); }
}
}

#pragma once

#include "action/input_verification.hpp"

#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <oleacc.h>
#include <UIAutomationClient.h>
#include <UIAutomationCoreApi.h>
#include <wrl/client.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <future>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace hmi::action::detail
{
inline bool legacy_text_editable(DWORD role, DWORD state)
{
    return role == ROLE_SYSTEM_TEXT && (state & (STATE_SYSTEM_READONLY | STATE_SYSTEM_UNAVAILABLE)) == 0;
}

bool wechat_input_host_focus(HWND window, DWORD pid, HWND focus);

struct InputObservationEvidence
{
    VerificationOutcome outcome = VerificationOutcome::Unavailable;
    std::string reason = "readback_unavailable";
    double before_ms = -1.0;
    double after_ms = -1.0;
    std::wstring font_name;
    std::string focus_reason;
    int automation_control_type = -1;
};

struct InputAnchorEvidence
{
    std::optional<RECT> bounds;
    bool caret = false;
    bool rejected = false;
    bool window_preview = false;
    std::vector<int> focus_id;
};

// One read-only MTA operation per TextInput owner. The delivery thread keeps
// control of input and OLE; this worker can never send keys or change a value.
class InputObservationWorker
{
    using Clock = std::chrono::steady_clock;
    template<class T> using ComPtr = Microsoft::WRL::ComPtr<T>;

public:
    struct Job
    {
        std::mutex mutex;
        std::condition_variable changed;
        std::atomic<bool> cancelled{false};
        std::atomic<DWORD> thread_id{0};
        std::promise<void> completed;
        std::promise<std::vector<int>> captured_focus;
        std::promise<InputAnchorEvidence> captured_anchor;
        HWND window = nullptr;
        HWND focus = nullptr;
        DWORD pid = 0;
        std::wstring text;
        std::vector<int> expected_focus;
        bool capture_focus_only = false;
        bool capture_anchor_only = false;
        bool allow_terminal = false;
        bool allow_wechat = false;
        bool writable_focus = false;
        bool before_ready = false;
        bool input_finished = false;
        bool delivered = false;
        bool done = false;
        InputObservationEvidence evidence;
    };
    using Ticket = std::shared_ptr<Job>;

    InputObservationWorker() = default;
    InputObservationWorker(const InputObservationWorker &) = delete;
    InputObservationWorker &operator=(const InputObservationWorker &) = delete;
    ~InputObservationWorker()
    {
        cancel(job_);
        if (!worker_.joinable()) return;
        if (!busy()) worker_.join();
        else worker_.detach(); // Only the shared job and copied values outlive the owner.
    }

    bool busy() const
    {
        return completed_.valid() && completed_.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready;
    }

    Ticket begin(std::wstring text, HWND window, DWORD pid, HWND focus,
                 std::vector<int> expected_focus, bool allow_terminal, bool allow_wechat)
    {
        const auto started = Clock::now();
        auto job = std::make_shared<Job>();
        job->text = std::move(text);
        job->window = window;
        job->focus = focus;
        job->pid = pid;
        job->expected_focus = std::move(expected_focus);
        job->allow_terminal = allow_terminal;
        job->allow_wechat = allow_wechat;
        if (!start(job)) return {};
        std::unique_lock lock(job->mutex);
        const bool ready = job->changed.wait_for(lock, std::chrono::milliseconds(150), [&] { return job->before_ready; });
        job->evidence.before_ms = milliseconds(started);
        if (!ready)
        {
            // A completed read that missed the deadline cannot authorize this write.
            job->cancelled.store(true);
            job->evidence.reason = "before_read_timeout";
            job->evidence.focus_reason = "before_read_timeout";
            lock.unlock();
            cancel(job);
        }
        return job;
    }

    std::shared_future<std::vector<int>> capture_focus(HWND window, DWORD pid, HWND focus,
                                                        bool require_wechat_editor = false,
                                                        const std::vector<int> &expected_writable_focus = {})
    {
        auto job = std::make_shared<Job>();
        job->window = window;
        job->pid = pid;
        job->focus = focus;
        job->capture_focus_only = true;
        job->allow_wechat = require_wechat_editor;
        job->expected_focus = expected_writable_focus;
        auto captured = job->captured_focus.get_future().share();
        if (!start(job)) return {};
        return captured;
    }

    std::future<InputAnchorEvidence> capture_anchor(HWND window, DWORD pid, HWND focus,
                                                   std::vector<int> expected_focus)
    {
        auto job = std::make_shared<Job>();
        job->window = window;
        job->pid = pid;
        job->focus = focus;
        job->expected_focus = std::move(expected_focus);
        job->capture_anchor_only = true;
        auto captured = job->captured_anchor.get_future();
        if (!start(job)) return {};
        return captured;
    }

    void cancel_anchor()
    {
        if (job_ && job_->capture_anchor_only && busy()) cancel(job_);
    }

    static bool permits_input(const Ticket &job)
    {
        if (!job) return false;
        std::lock_guard lock(job->mutex);
        return job->writable_focus && !job->cancelled.load();
    }

    InputObservationEvidence finish(const Ticket &job, bool delivered)
    {
        if (!job) return {VerificationOutcome::Unavailable, "readback_busy_or_unavailable"};
        const auto started = Clock::now();
        std::unique_lock lock(job->mutex);
        job->delivered = delivered;
        job->input_finished = true;
        job->changed.notify_all();
        if (!job->cancelled.load() && !job->done)
        {
            if (!job->changed.wait_for(lock, std::chrono::milliseconds(300), [&] { return job->done; }))
            {
                job->cancelled.store(true);
                job->evidence.outcome = VerificationOutcome::Unavailable;
                job->evidence.reason = "after_read_timeout";
                job->evidence.after_ms = milliseconds(started);
                const auto evidence = job->evidence;
                lock.unlock();
                cancel(job);
                return evidence;
            }
        }
        return job->evidence;
    }

private:
    bool start(const Ticket &job)
    {
        if (busy()) return false;
        if (worker_.joinable()) worker_.join();
        completed_ = job->completed.get_future();
        job_ = job;
        try { worker_ = std::thread([job] { run(job); }); }
        catch (...)
        {
            job_.reset();
            completed_ = {};
            return false;
        }
        return true;
    }

    static double milliseconds(Clock::time_point started)
    {
        return std::chrono::duration<double, std::milli>(Clock::now() - started).count();
    }

    static void cancel(const Ticket &job)
    {
        if (!job) return;
        job->cancelled.store(true);
        job->changed.notify_all();
        const DWORD thread = job->thread_id.load();
        if (thread) CoCancelCall(thread, 0);
    }

    static bool matches(const Job &job)
    {
        if (job.cancelled.load() || GetForegroundWindow() != job.window) return false;
        DWORD pid = 0;
        const DWORD thread = GetWindowThreadProcessId(job.window, &pid);
        if (pid != job.pid) return false;
        if (job.focus)
        {
            GUITHREADINFO info{};
            info.cbSize = sizeof(info);
            if (!GetGUIThreadInfo(thread, &info) || info.hwndFocus != job.focus) return false;
        }
        return true;
    }

    static bool range_text(IUIAutomationTextRange *range, std::wstring &out)
    {
        BSTR value = nullptr;
        const HRESULT status = range->GetText(static_cast<int>(maximum_verification_text_units + 1), &value);
        if (FAILED(status)) { SysFreeString(value); return false; }
        const UINT size = value ? SysStringLen(value) : 0;
        if (size > maximum_verification_text_units) { SysFreeString(value); return false; }
        out.assign(value ? value : L"", size);
        SysFreeString(value);
        return true;
    }

    static InputTextSnapshot snapshot(IUIAutomationTextPattern *pattern, std::wstring *font)
    {
        InputTextSnapshot result;
        ComPtr<IUIAutomationTextRange> document;
        ComPtr<IUIAutomationTextRangeArray> selection;
        if (FAILED(pattern->get_DocumentRange(&document)) || !document ||
            !range_text(document.Get(), result.text)) return result;
        result.available = result.complete = true;
        int count = 0;
        ComPtr<IUIAutomationTextRange> selected;
        if (FAILED(pattern->GetSelection(&selection)) || !selection ||
            FAILED(selection->get_Length(&count)) || count != 1 ||
            FAILED(selection->GetElement(0, &selected)) || !selected) return result;
        ComPtr<IUIAutomationTextRange> prefix;
        std::wstring start_text, end_text, rechecked;
        if (FAILED(document->Clone(&prefix)) ||
            FAILED(prefix->MoveEndpointByRange(TextPatternRangeEndpoint_End, selected.Get(), TextPatternRangeEndpoint_Start)) ||
            !range_text(prefix.Get(), start_text) ||
            FAILED(prefix->MoveEndpointByRange(TextPatternRangeEndpoint_End, selected.Get(), TextPatternRangeEndpoint_End)) ||
            !range_text(prefix.Get(), end_text) || !range_text(document.Get(), rechecked) ||
            rechecked != result.text || start_text.size() > end_text.size() ||
            result.text.compare(0, start_text.size(), start_text) != 0 ||
            result.text.compare(0, end_text.size(), end_text) != 0) return result;
        result.selection_begin = start_text.size();
        result.selection_end = end_text.size();
        result.selection_available = true;
        if (font)
        {
            VARIANT value;
            VariantInit(&value);
            if (SUCCEEDED(selected->GetAttributeValue(UIA_FontNameAttributeId, &value)) &&
                value.vt == VT_BSTR && value.bstrVal && SysStringLen(value.bstrVal) <= 256)
                font->assign(value.bstrVal, SysStringLen(value.bstrVal));
            VariantClear(&value);
        }
        return result;
    }

    static bool terminal_text_focus(IUIAutomation *automation, IUIAutomationElement *element,
                                    const Job &job)
    {
        if (!automation || !element) return false;
        ComPtr<IUIAutomationTreeWalker> walker;
        if (FAILED(automation->get_ControlViewWalker(&walker)) || !walker) return false;

        ComPtr<IUIAutomationElement> current = element;
        for (int depth = 0; current && depth < 8; ++depth)
        {
            int pid = 0;
            if (FAILED(current->get_CurrentProcessId(&pid)) || static_cast<DWORD>(pid) != job.pid)
                return false;

            CONTROLTYPEID type = 0;
            BSTR name = nullptr;
            const bool identified = SUCCEEDED(current->get_CurrentControlType(&type)) &&
                SUCCEEDED(current->get_CurrentClassName(&name)) && name;
            const bool terminal = identified && type == UIA_TextControlTypeId &&
                std::wstring_view(name, SysStringLen(name)) == L"TermControl";
            SysFreeString(name);
            if (terminal) return true;

            ComPtr<IUIAutomationElement> parent;
            if (FAILED(walker->GetParentElement(current.Get(), &parent)) || !parent) break;
            current = std::move(parent);
        }
        return false;
    }

    static bool terminal_input_host_focus(const Job &job)
    {
        if (!job.allow_terminal || !job.window || !job.focus ||
            (job.focus != job.window && !IsChild(job.window, job.focus))) return false;
        DWORD pid = 0;
        if (GetWindowThreadProcessId(job.focus, &pid) == 0 || pid != job.pid) return false;
        wchar_t name[64]{};
        const int length = GetClassNameW(job.focus, name, static_cast<int>(sizeof(name) / sizeof(name[0])));
        return length > 0 && std::wstring_view(name, static_cast<std::size_t>(length)) ==
            L"Windows.UI.Input.InputSite.WindowClass";
    }

    struct FocusEditability
    {
        std::optional<bool> writable;
        const char *reason = "";
        int control_type = -1;
    };

    static FocusEditability writable_focus(IUIAutomation *automation, IUIAutomationElement *element,
                                           const Job &job, bool &wechat_compatibility)
    {
        BOOL focused = FALSE, enabled = FALSE, password = TRUE;
        if (FAILED(element->get_CurrentHasKeyboardFocus(&focused))) return {std::nullopt, "keyboard_focus_unavailable"};
        if (!focused) return {false, "keyboard_focus_lost"};
        if (FAILED(element->get_CurrentIsEnabled(&enabled))) return {std::nullopt, "enabled_state_unavailable"};
        if (!enabled) return {false, "disabled"};
        if (FAILED(element->get_CurrentIsPassword(&password))) return {std::nullopt, "password_state_unavailable"};
        if (password) return {false, "password"};

        CONTROLTYPEID type = 0;
        if (FAILED(element->get_CurrentControlType(&type))) return {std::nullopt, "control_type_unavailable"};
        // Missing evidence permits a meter, but cannot authorize input or captions.
        const std::optional<bool> unsupported = job.capture_anchor_only ? std::nullopt : std::optional<bool>(false);
        const bool wechat_host = job.allow_wechat ||
            (job.capture_anchor_only && wechat_input_host_focus(job.window, job.pid, job.focus));
        if (wechat_host && wechat_input_host_focus(job.window, job.pid, job.focus))
        {
            // WeChat's Qt and Chromium editors do not consistently expose an editable UIA pattern.
            UIA_HWND native_window = nullptr;
            if (SUCCEEDED(element->get_CurrentNativeWindowHandle(&native_window)) && native_window)
            {
                const HWND host = reinterpret_cast<HWND>(native_window);
                if (host != job.window && host != job.focus && !IsChild(job.window, host))
                    return {false, "focus_outside_wechat_host", type};
            }

            ComPtr<IUIAutomationValuePattern> value;
            const HRESULT value_status = element->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&value));
            if (SUCCEEDED(value_status) && value)
            {
                BOOL read_only = TRUE;
                if (FAILED(value->get_CurrentIsReadOnly(&read_only))) return {unsupported, "read_only_state_unavailable", type};
                if (read_only) return {false, "read_only", type};
                wechat_compatibility = true;
                return {true, "wechat_writable_value", type};
            }

            ComPtr<IUIAutomationTextPattern> text;
            const HRESULT text_status = element->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&text));
            if (SUCCEEDED(text_status) && text)
            {
                const auto caret = active_text_range(element, true);
                if (!caret) return {unsupported, "editor_caret_unavailable", type};
                VARIANT read_only{};
                if (FAILED(caret->GetAttributeValue(UIA_IsReadOnlyAttributeId, &read_only)) || read_only.vt != VT_BOOL)
                {
                    VariantClear(&read_only);
                    return {unsupported, "read_only_state_unavailable", type};
                }
                const bool writable = read_only.boolVal == VARIANT_FALSE;
                VariantClear(&read_only);
                if (!writable) return {false, "read_only", type};
                wechat_compatibility = true;
                return {true, "wechat_writable_caret", type};
            }

            const bool text_surface = type == UIA_WindowControlTypeId || type == UIA_PaneControlTypeId ||
                type == UIA_CustomControlTypeId || type == UIA_EditControlTypeId ||
                type == UIA_DocumentControlTypeId || type == UIA_TextControlTypeId ||
                type == UIA_ComboBoxControlTypeId;
            if (!text_surface) return {unsupported, "unsupported_control_type", type};
            wechat_compatibility = true;
            return {true, "wechat_compatible_host", type};
        }
        if (job.allow_terminal && (terminal_text_focus(automation, element, job) ||
                                    terminal_input_host_focus(job))) return {true, "terminal_input_host", type};

        const bool combo_box = type == UIA_ComboBoxControlTypeId;
        if (!combo_box && type != UIA_EditControlTypeId && type != UIA_DocumentControlTypeId)
            return {unsupported, "unsupported_control_type", type};
        ComPtr<IUIAutomationValuePattern> value;
        BOOL read_only = TRUE;
        const bool has_value = SUCCEEDED(element->GetCurrentPatternAs(UIA_ValuePatternId, IID_PPV_ARGS(&value))) &&
            value && SUCCEEDED(value->get_CurrentIsReadOnly(&read_only));
        if (combo_box)
        {
            // Autocomplete fields expose both an editable value and a text model.
            if (has_value && read_only) return {false, "read_only", type};
            ComPtr<IUIAutomationTextPattern> text;
            if (has_value && SUCCEEDED(element->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&text))) && text)
                return {true, "writable_combobox", type};
            return {unsupported, "combobox_editor_pattern_unavailable", type};
        }
        if (has_value) return {!read_only, read_only ? "read_only" : "writable_value", type};

        // Some focused editors only expose their writable selection through TextPattern.
        const bool allow_selection = job.capture_anchor_only || type == UIA_EditControlTypeId;
        ComPtr<IUIAutomationLegacyIAccessiblePattern> legacy;
        DWORD role = 0, state = 0;
        if (SUCCEEDED(element->GetCurrentPatternAs(UIA_LegacyIAccessiblePatternId, IID_PPV_ARGS(&legacy))) && legacy &&
            SUCCEEDED(legacy->get_CurrentRole(&role)) && SUCCEEDED(legacy->get_CurrentState(&state)))
        {
            if (legacy_text_editable(role, state) && !(state & STATE_SYSTEM_PROTECTED)) return {true, "writable_legacy_text", type};
            if (allow_selection && (state & (STATE_SYSTEM_READONLY | STATE_SYSTEM_UNAVAILABLE |
                                              STATE_SYSTEM_PROTECTED))) return {false, "legacy_text_restricted", type};
        }

        const auto caret = active_text_range(element, allow_selection);
        if (!caret) return {std::nullopt, "editor_caret_unavailable", type};
        VARIANT attribute{};
        std::optional<bool> writable;
        if (SUCCEEDED(caret->GetAttributeValue(UIA_IsReadOnlyAttributeId, &attribute)) && attribute.vt == VT_BOOL)
            writable = attribute.boolVal == VARIANT_FALSE;
        VariantClear(&attribute);
        if (!writable.has_value()) return {std::nullopt, "read_only_state_unavailable", type};
        return {writable, *writable ? "writable_caret" : "read_only", type};
    }

    static std::vector<int> runtime_id(IUIAutomationElement *element)
    {
        SAFEARRAY *array = nullptr;
        const HRESULT status = element->GetRuntimeId(&array);
        const std::unique_ptr<SAFEARRAY, decltype(&SafeArrayDestroy)> owned(array, &SafeArrayDestroy);
        if (FAILED(status) || !array || SafeArrayGetDim(array) != 1 || SafeArrayGetElemsize(array) != sizeof(int))
            return {};
        LONG first = 0, last = 0;
        if (FAILED(SafeArrayGetLBound(array, 1, &first)) || FAILED(SafeArrayGetUBound(array, 1, &last)) ||
            last < first || static_cast<std::int64_t>(last) - first >= 64) return {};
        const auto size = static_cast<std::size_t>(last - first + 1);
        std::vector<int> id(size);
        for (std::size_t index = 0; index < size; ++index)
        {
            LONG at = first + static_cast<LONG>(index);
            if (FAILED(SafeArrayGetElement(array, &at, &id[index]))) return {};
        }
        return id;
    }

    static bool focus_matches(IUIAutomation *automation, const Job &job)
    {
        ComPtr<IUIAutomationElement> current;
        return matches(job) && SUCCEEDED(automation->GetFocusedElement(&current)) && current &&
            runtime_id(current.Get()) == job.expected_focus && matches(job);
    }

    static ComPtr<IUIAutomationTextRange> selection_caret(IUIAutomationElement *element)
    {
        ComPtr<IUIAutomationTextPattern> text;
        ComPtr<IUIAutomationTextRangeArray> selection;
        ComPtr<IUIAutomationTextRange> range;
        int count = 0;
        if (FAILED(element->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&text))) || !text ||
            FAILED(text->GetSelection(&selection)) || !selection ||
            FAILED(selection->get_Length(&count)) || count != 1 ||
            FAILED(selection->GetElement(0, &range)) || !range ||
            FAILED(range->MoveEndpointByRange(TextPatternRangeEndpoint_Start, range.Get(), TextPatternRangeEndpoint_End)))
            return {};
        return range;
    }

    static ComPtr<IUIAutomationTextRange> active_text_range(IUIAutomationElement *element, bool allow_selection)
    {
        ComPtr<IUIAutomationTextPattern2> text;
        ComPtr<IUIAutomationTextRange> caret;
        BOOL active = FALSE;
        if (SUCCEEDED(element->GetCurrentPatternAs(UIA_TextPattern2Id, IID_PPV_ARGS(&text))) && text &&
            SUCCEEDED(text->GetCaretRange(&active, &caret)) && active && caret)
            return caret;
        return allow_selection ? selection_caret(element) : ComPtr<IUIAutomationTextRange>{};
    }

    static bool visible_bounds(const RECT &bounds)
    {
        return bounds.left < bounds.right && bounds.top < bounds.bottom &&
            static_cast<std::int64_t>(bounds.right) - bounds.left <= std::numeric_limits<LONG>::max() &&
            static_cast<std::int64_t>(bounds.bottom) - bounds.top <= std::numeric_limits<LONG>::max() &&
            MonitorFromRect(&bounds, MONITOR_DEFAULTTONULL) != nullptr;
    }

    static std::optional<RECT> range_edge(IUIAutomationTextRange *range, bool trailing)
    {
        SAFEARRAY *array = nullptr;
        const HRESULT status = range->GetBoundingRectangles(&array);
        const std::unique_ptr<SAFEARRAY, decltype(&SafeArrayDestroy)> owned(array, &SafeArrayDestroy);
        LONG first = 0, last = 0;
        VARTYPE type = VT_EMPTY;
        if (FAILED(status) || !array || SafeArrayGetDim(array) != 1 ||
            FAILED(SafeArrayGetVartype(array, &type)) || type != VT_R8 ||
            FAILED(SafeArrayGetLBound(array, 1, &first)) || FAILED(SafeArrayGetUBound(array, 1, &last)))
            return std::nullopt;
        const auto count = static_cast<std::int64_t>(last) - first + 1;
        if (count < 4 || count > 256 || count % 4 != 0) return std::nullopt;

        for (std::int64_t offset = 0; offset < count; offset += 4)
        {
            const auto rectangle = trailing ? count - offset - 4 : offset;
            double values[4]{};
            bool valid = true;
            for (int i = 0; i < 4; ++i)
            {
                LONG index = static_cast<LONG>(first + rectangle + i);
                if (FAILED(SafeArrayGetElement(array, &index, &values[i])) || !std::isfinite(values[i]))
                { valid = false; break; }
            }
            if (!valid || values[2] < 0 || values[3] <= 0) continue;
            const double x = trailing ? std::ceil(values[0] + values[2]) : std::floor(values[0]);
            const double top = std::floor(values[1]);
            const double bottom = std::ceil(values[1] + values[3]);
            constexpr double low = std::numeric_limits<LONG>::lowest();
            constexpr double high = std::numeric_limits<LONG>::max();
            if (x < low || x >= high || top < low || bottom > high || top >= bottom) continue;
            const LONG left = static_cast<LONG>(x);
            const RECT bounds{left, static_cast<LONG>(top), left + 1, static_cast<LONG>(bottom)};
            if (visible_bounds(bounds)) return bounds;
        }
        return std::nullopt;
    }

    static std::optional<RECT> caret_bounds(IUIAutomationElement *element)
    {
        const auto caret = active_text_range(element, true);
        if (!caret) return std::nullopt;
        if (auto bounds = range_edge(caret.Get(), false)) return bounds;

        // Empty ranges usually have no rectangles. Probe the adjacent character
        // on either side without reading or changing the target's text.
        for (const int direction : {1, -1})
        {
            ComPtr<IUIAutomationTextRange> neighbor;
            if (FAILED(caret->Clone(&neighbor)) || !neighbor) continue;
            const auto endpoint = direction > 0 ? TextPatternRangeEndpoint_End : TextPatternRangeEndpoint_Start;
            int moved = 0;
            if (FAILED(neighbor->MoveEndpointByUnit(endpoint, TextUnit_Character, direction, &moved)) || moved != direction)
                continue;
            if (auto bounds = range_edge(neighbor.Get(), direction < 0)) return bounds;
        }
        return std::nullopt;
    }

    static InputAnchorEvidence observe_anchor(IUIAutomation *automation, IUIAutomationElement *element, const Job &job)
    {
        InputAnchorEvidence result;
        auto first_id = runtime_id(element);
        if (first_id.empty()) return result;
        if (!matches(job) || (!job.expected_focus.empty() && first_id != job.expected_focus))
        {
            result.rejected = true;
            return result;
        }
        bool wechat_compatibility = false;
        const auto editable = writable_focus(automation, element, job, wechat_compatibility).writable;
        if (editable == false)
        {
            result.rejected = true;
            return result;
        }
        BOOL offscreen = FALSE;
        if (editable.value_or(false) &&
            (FAILED(element->get_CurrentIsOffscreen(&offscreen)) || !offscreen))
        {
            result.window_preview = true;
            // Qt can verify window focus while withholding the composer bounds.
            if (!wechat_compatibility)
            {
                result.bounds = caret_bounds(element);
                result.caret = result.bounds.has_value();
                if (!result.caret)
                {
                    RECT bounds{};
                    if (SUCCEEDED(element->get_CurrentBoundingRectangle(&bounds)) && visible_bounds(bounds))
                        result.bounds = bounds;
                }
            }
        }

        ComPtr<IUIAutomationElement> current;
        if (FAILED(automation->GetFocusedElement(&current)) || !current) return {};
        const auto current_id = runtime_id(current.Get());
        if (!matches(job) || (!current_id.empty() && current_id != first_id))
        {
            InputAnchorEvidence rejected;
            rejected.rejected = true;
            return rejected;
        }
        if (current_id.empty()) return {};
        result.focus_id = std::move(first_id);
        return result;
    }

    static void run(const Ticket &job) noexcept
    {
        job->thread_id.store(GetCurrentThreadId());
        if (job->capture_anchor_only) SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        CoEnableCallCancellation(nullptr);
        std::vector<int> captured_focus;
        InputAnchorEvidence captured_anchor;
        try
        {
            InputTextSnapshot before;
            ComPtr<IUIAutomation> automation;
            ComPtr<IUIAutomationElement> element;
            ComPtr<IUIAutomationTextPattern> pattern;
            std::wstring font;
            bool ready = SUCCEEDED(com) && matches(*job) &&
                SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation8, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&automation)));
            if (!ready && SUCCEEDED(com) && matches(*job))
                ready = SUCCEEDED(CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&automation)));
            ComPtr<IUIAutomation2> timed;
            if (automation && SUCCEEDED(automation.As(&timed)))
            {
                timed->put_ConnectionTimeout(100);
                timed->put_TransactionTimeout(100);
            }
            int pid = 0;
            const bool focus_identified = ready && automation &&
                SUCCEEDED(automation->GetFocusedElement(&element)) && element &&
                SUCCEEDED(element->get_CurrentProcessId(&pid));
            const bool focus_available = focus_identified && static_cast<DWORD>(pid) == job->pid;
            if (job->capture_focus_only && focus_available)
            {
                bool wechat_editor = false;
                if (!job->expected_focus.empty())
                {
                    if (runtime_id(element.Get()) == job->expected_focus &&
                        writable_focus(automation.Get(), element.Get(), *job, wechat_editor).writable.value_or(false) &&
                        (!job->allow_wechat || wechat_editor) && focus_matches(automation.Get(), *job))
                        captured_focus = job->expected_focus;
                }
                else if (!job->allow_wechat ||
                    (writable_focus(automation.Get(), element.Get(), *job, wechat_editor).writable.value_or(false) && wechat_editor))
                {
                    auto id = runtime_id(element.Get());
                    if (matches(*job)) captured_focus = std::move(id);
                }
            }
            if (job->capture_anchor_only)
            {
                if (focus_available) captured_anchor = observe_anchor(automation.Get(), element.Get(), *job);
                else captured_anchor.rejected = !matches(*job);
            }
            const bool verify_focus = !job->capture_anchor_only && !job->capture_focus_only && !job->expected_focus.empty();
            const bool same_focus = focus_available && verify_focus && runtime_id(element.Get()) == job->expected_focus;
            bool wechat_compatibility = false;
            const auto editability = same_focus ? writable_focus(automation.Get(), element.Get(), *job, wechat_compatibility)
                                                : FocusEditability{};
            const bool writable = editability.writable.value_or(false);
            ready = focus_available && !job->capture_focus_only && !job->capture_anchor_only && (!verify_focus || writable) &&
                SUCCEEDED(element->GetCurrentPatternAs(UIA_TextPatternId, IID_PPV_ARGS(&pattern))) && pattern;
            if (ready)
            {
                ComPtr<IUIAutomationTextPattern2> text2;
                if (SUCCEEDED(element->GetCurrentPatternAs(UIA_TextPattern2Id, IID_PPV_ARGS(&text2))) && text2)
                {
                    BOOL active = FALSE;
                    ComPtr<IUIAutomationTextRange> caret;
                    if (FAILED(text2->GetCaretRange(&active, &caret)) || !active) ready = false;
                }
            }
            if (ready && matches(*job)) before = snapshot(pattern.Get(), &font);
            const bool may_write = writable && focus_matches(automation.Get(), *job);
            const char *reason = before.selection_available ? "awaiting_delivery" :
                wechat_compatibility ? "wechat_qt_window_paste" : "text_or_selection_unavailable";
            if (verify_focus && !may_write)
            {
                if (!automation) reason = "focus_provider_unavailable";
                else if (!focus_available) reason = "focus_lookup_unavailable";
                else if (!same_focus || writable) reason = "focus_changed";
                else reason = "focus_editability_unconfirmed";
            }
            {
                std::lock_guard lock(job->mutex);
                job->before_ready = true;
                job->writable_focus = may_write && !job->cancelled.load();
                job->evidence.font_name = std::move(font);
                if (!job->cancelled.load())
                {
                    job->evidence.reason = reason;
                    if (verify_focus)
                    {
                        job->evidence.focus_reason = same_focus && (!writable || may_write) ? editability.reason : reason;
                        job->evidence.automation_control_type = editability.control_type;
                    }
                }
            }
            job->changed.notify_all();
            if (before.selection_available && matches(*job))
            {
                std::unique_lock lock(job->mutex);
                job->changed.wait(lock, [&] { return job->input_finished || job->cancelled.load(); });
                const bool delivered = job->delivered;
                lock.unlock();
                if (delivered && matches(*job))
                {
                    const auto started = Clock::now();
                    InputVerificationResult verification;
                    do
                    {
                        ComPtr<IUIAutomationElement> current;
                        BOOL same = FALSE;
                        const bool same_control = matches(*job) &&
                            SUCCEEDED(automation->GetFocusedElement(&current)) && current &&
                            SUCCEEDED(automation->CompareElements(element.Get(), current.Get(), &same)) && same;
                        if (!same_control) { verification = {VerificationOutcome::Unavailable, "control_changed"}; break; }
                        const auto after = snapshot(pattern.Get(), nullptr);
                        ComPtr<IUIAutomationElement> rechecked;
                        BOOL still_same = FALSE;
                        if (!matches(*job) || FAILED(automation->GetFocusedElement(&rechecked)) || !rechecked ||
                            FAILED(automation->CompareElements(element.Get(), rechecked.Get(), &still_same)) || !still_same)
                        { verification = {VerificationOutcome::Unavailable, "control_changed"}; break; }
                        verification = verify_input_change(before, after, job->text, true);
                        if (verification.outcome == VerificationOutcome::Verified || job->cancelled.load()) break;
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    } while (milliseconds(started) < 200.0);
                    std::lock_guard evidence_lock(job->mutex);
                    if (!job->cancelled.load())
                    {
                        job->evidence.outcome = verification.outcome;
                        job->evidence.reason = verification.reason;
                        job->evidence.after_ms = milliseconds(started);
                    }
                }
            }
        }
        catch (...)
        {
            std::lock_guard lock(job->mutex);
            if (!job->cancelled.load()) job->evidence.reason = "readback_failed";
        }
        CoDisableCallCancellation(nullptr);
        if (SUCCEEDED(com)) CoUninitialize();
        {
            std::lock_guard lock(job->mutex);
            job->before_ready = job->done = true;
            // A released waiter must also see the worker slot as available.
            try { job->completed.set_value(); } catch (...) { }
        }
        if (job->capture_focus_only)
            job->captured_focus.set_value(std::move(captured_focus));
        if (job->capture_anchor_only)
        {
            if (job->cancelled.load()) captured_anchor = {};
            job->captured_anchor.set_value(std::move(captured_anchor));
        }
        job->changed.notify_all();
    }

    Ticket job_;
    std::thread worker_;
    std::future<void> completed_;
};
}

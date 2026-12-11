#include "app/capture_anchor.hpp"

#include "action/input_observation.hpp"
#include "app/capture_hud.hpp"

#include <chrono>
#include <future>
#include <utility>
#include <vector>

namespace hmi::app
{
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

struct CaptureAnchorObserver::Impl
{
    action::detail::InputObservationWorker worker;
    std::future<action::detail::InputAnchorEvidence> pending;
    std::vector<int> focus_id;
    CaptureAnchorObservation cached;
    std::uint64_t request = 0;
    Clock::time_point next_probe;
    Clock::time_point started;
    Clock::time_point expires;
};

CaptureAnchorObserver::CaptureAnchorObserver() noexcept = default;
CaptureAnchorObserver::~CaptureAnchorObserver() = default;

CaptureAnchorObservation CaptureAnchorObserver::poll(const CaptureHudState &state)
{
    if (!state.request_id || !state.foreground || !state.focus || !state.pid) return {};
    if (!impl_) impl_ = std::make_unique<Impl>();
    auto &impl = *impl_;
    const auto now = Clock::now();
    if (impl.request != state.request_id)
    {
        if (impl.pending.valid()) impl.worker.cancel_anchor();
        impl.pending = {};
        impl.focus_id.clear();
        impl.cached = {};
        impl.request = state.request_id;
        impl.next_probe = now;
    }

    if (impl.pending.valid())
    {
        if (impl.pending.wait_for(0ms) == std::future_status::ready)
        {
            auto observed = impl.pending.get();
            if (!observed.focus_id.empty()) impl.focus_id = std::move(observed.focus_id);
            impl.cached = {};
            impl.cached.rejected = observed.rejected;
            impl.cached.window_preview = observed.window_preview;
            impl.expires = now + 500ms;
            if (observed.bounds && !observed.rejected)
            {
                const auto &bounds = *observed.bounds;
                impl.cached.anchor = CaptureHudAnchor{bounds.left, bounds.top, bounds.right, bounds.bottom, observed.caret};
            }
        }
        else if (now - impl.started >= 350ms)
        {
            impl.worker.cancel_anchor();
            impl.pending = {};
            impl.cached = {};
        }
    }

    if (!impl.cached.rejected && !impl.pending.valid() && now >= impl.next_probe)
    {
        impl.pending = impl.worker.capture_anchor(reinterpret_cast<HWND>(state.foreground), state.pid,
            reinterpret_cast<HWND>(state.focus), impl.focus_id);
        impl.started = now;
        impl.next_probe = now + 250ms;
    }
    if (!impl.cached.rejected && now >= impl.expires) impl.cached = {};
    return impl.cached;
}
}

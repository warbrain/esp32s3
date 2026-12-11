#pragma once

#include <memory>
#include <optional>

namespace hmi::app
{
struct CaptureHudState;

// Physical screen coordinates returned by Windows UI Automation.
struct CaptureHudAnchor
{
    long left;
    long top;
    long right;
    long bottom;
    bool caret;
};

struct CaptureAnchorObservation
{
    std::optional<CaptureHudAnchor> anchor;
    bool rejected = false;
    bool window_preview = false;
};

class CaptureAnchorObserver
{
public:
    CaptureAnchorObserver() noexcept;
    ~CaptureAnchorObserver();
    CaptureAnchorObserver(const CaptureAnchorObserver &) = delete;
    CaptureAnchorObserver &operator=(const CaptureAnchorObserver &) = delete;

    // Called by the overlay thread only when the native caret is unavailable.
    CaptureAnchorObservation poll(const CaptureHudState &state);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}

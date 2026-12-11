#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace hmi::app
{
enum class CaptureHudPhase { Hidden, Listening, Recognizing, Streaming, CapturingForFinal, Finalizing, Final };

struct CaptureWaveSample
{
    float minimum = 0.0f;
    float maximum = 0.0f;
};

inline constexpr std::size_t capture_waveform_bins = 32;

struct CaptureHudState
{
    CaptureHudPhase phase = CaptureHudPhase::Hidden;
    std::uint64_t request_id = 0;
    std::uintptr_t foreground = 0;
    std::uintptr_t focus = 0;
    unsigned long pid = 0;
    std::array<CaptureWaveSample, capture_waveform_bins> waveform{}; // Oldest to newest, normalized −1…1.
    std::size_t waveform_count = 0;
    std::string transcript;
};

class CaptureHud
{
public:
    CaptureHud() noexcept;
    ~CaptureHud();
    CaptureHud(const CaptureHud &) = delete;
    CaptureHud &operator=(const CaptureHud &) = delete;

    // Call from the CLI thread. The HUD pumps only its own window messages.
    void update(const CaptureHudState &state) noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}

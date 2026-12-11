#pragma once

#include "api/neteq/tick_timer.h"
#include "modules/audio_coding/neteq/reorder_optimizer.h"
#include "modules/audio_coding/neteq/underrun_optimizer.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace hmi::net::detail
{
// Estimate the reorder deadline without changing the decoder, sample clock, or
// repair protocol. NetEq's optimizers operate on extra packet transit time.
class OpusJitterBuffer
{
public:
    using Clock = std::chrono::steady_clock;
    static constexpr auto reorder_floor = std::chrono::milliseconds(60);
    static constexpr auto repair_floor = std::chrono::milliseconds(110);
    static constexpr auto repair_ceiling = std::chrono::milliseconds(230);

    OpusJitterBuffer()
    {
        underrun_.Reset();
        reorder_.Reset();
    }

    bool observe(std::uint16_t sequence, std::uint32_t sender_ms, Clock::time_point arrival)
    {
        const auto arrived_ms = std::chrono::duration_cast<std::chrono::milliseconds>(arrival.time_since_epoch()).count();
        const unsigned forward = latest_ ? static_cast<std::uint16_t>(sequence - latest_->sequence) : 1u;
        const bool reordered = forward >= 0x8000;
        const auto behind = reordered ? 0x10000u - forward : 0u;
        if (forward == 0 || behind >= 64 || (reordered && (seen_ & (std::uint64_t{1} << behind))))
            return false;

        // The board stamps a packet when it is offered to QUIC. Using this
        // clock avoids mistaking intentionally burst-sent pre-roll for jitter.
        const auto sender_delta = latest_ ?
            std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(sender_ms - latest_->sender_ms)) : 0;
        if ((reordered && sender_delta > 0) || (!reordered && sender_delta < 0))
            return false;

        const auto sender_elapsed = latest_ ? latest_->sender_elapsed + sender_delta : 0;
        const auto transit = static_cast<std::int64_t>(arrived_ms) - sender_elapsed;
        if (reordered)
        {
            seen_ |= std::uint64_t{1} << behind;
        }
        else
        {
            seen_ = forward >= 64 ? std::uint64_t{1} : (seen_ << forward) | 1;
            latest_ = Packet{sequence, sender_ms, sender_elapsed};
            transit_history_[next_transit_] = transit;
            next_transit_ = (next_transit_ + 1) % transit_history_.size();
            transit_count_ = std::min(transit_count_ + 1, transit_history_.size());
        }
        const auto minimum = *std::min_element(transit_history_.begin(), transit_history_.begin() + transit_count_);
        // Upstream uses 100 buckets of 20 ms. Very late packets beyond this
        // range still count as strong jitter evidence within our bounded window.
        const auto delay = static_cast<int>(std::clamp<std::int64_t>(transit - minimum, 0, 1999));
        if (!reordered)
            underrun_.Update(delay);
        reorder_.Update(delay, reordered, underrun_.GetOptimalDelayMs().value_or(0));
        target_delay_ms_ = std::max(underrun_.GetOptimalDelayMs().value_or(0), reorder_.GetOptimalDelayMs().value_or(0));
        peak_delay_ms_ = std::max(peak_delay_ms_, static_cast<unsigned>(delay));
        ++sample_count_;
        return true;
    }

    std::chrono::milliseconds wait(bool repair_enabled) const noexcept
    {
        const auto extra_repair = repair_enabled ? repair_floor - reorder_floor : std::chrono::milliseconds::zero();
        return std::clamp(std::chrono::milliseconds(target_delay_ms_), reorder_floor,
                          repair_ceiling - (repair_floor - reorder_floor)) + extra_repair;
    }

    std::uint64_t sample_count() const noexcept { return sample_count_; }
    unsigned peak_delay_ms() const noexcept { return peak_delay_ms_; }

private:
    struct Packet
    {
        std::uint16_t sequence;
        std::uint32_t sender_ms;
        std::int64_t sender_elapsed;
    };

    // The original constants come from NetEq DelayManager::Config. Feed the
    // underrun estimator per packet because this path has no 10 ms playout tick.
    const webrtc::TickTimer tick_timer_;
    webrtc::UnderrunOptimizer underrun_{&tick_timer_, (1 << 30) * 95LL / 100, (1 << 15) * 983 / 1000, 2, std::nullopt};
    webrtc::ReorderOptimizer reorder_{(1 << 15) * 9993 / 10000, 20, 2};
    std::optional<Packet> latest_;
    std::uint64_t seen_ = 0;
    std::array<std::int64_t, 64> transit_history_{};
    std::size_t next_transit_ = 0;
    std::size_t transit_count_ = 0;
    int target_delay_ms_ = 0;
    unsigned peak_delay_ms_ = 0;
    std::uint64_t sample_count_ = 0;
};
} // namespace hmi::net::detail

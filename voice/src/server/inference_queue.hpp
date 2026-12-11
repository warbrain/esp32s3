#pragma once

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <list>
#include <mutex>
#include <utility>
#include <vector>

namespace hmi::server
{
class InferenceQueue
{
public:
    enum class Outcome { Acquired, Full, TimedOut, Stopped, Disconnected };

    class Lease
    {
    public:
        Lease() = default;
        Lease(const Lease &) = delete;
        Lease &operator=(const Lease &) = delete;
        Lease(Lease &&other) noexcept : owner_(std::exchange(other.owner_, nullptr)), index_(other.index_) {}
        ~Lease() { reset(); }

        explicit operator bool() const { return owner_ != nullptr; }
        std::size_t index() const { return index_; }

        void reset()
        {
            if (auto *owner = std::exchange(owner_, nullptr)) owner->release(index_);
        }

    private:
        friend class InferenceQueue;
        Lease(InferenceQueue &owner, std::size_t index) : owner_(&owner), index_(index) {}

        InferenceQueue *owner_ = nullptr;
        std::size_t index_ = 0;
    };

    struct State
    {
        std::size_t active;
        std::size_t queued;
    };

    InferenceQueue(std::size_t slots, std::size_t capacity, std::chrono::milliseconds timeout)
        : busy_(slots, false), capacity_(capacity), timeout_(timeout) {}

    template <typename IsDisconnected>
    Lease acquire(const IsDisconnected &disconnected, Outcome &outcome)
    {
        std::unique_lock lock(mutex_);
        outcome = Outcome::Stopped;
        if (stopped_) return {};
        if (waiters_.empty() && available() < busy_.size()) return occupy(outcome);
        outcome = Outcome::Full;
        if (waiters_.size() >= capacity_) return {};

        const auto deadline = Clock::now() + timeout_;
        const auto ticket = waiters_.insert(waiters_.end(), deadline);
        for (;;)
        {
            if (stopped_) { outcome = Outcome::Stopped; break; }
            if (disconnected()) { outcome = Outcome::Disconnected; break; }
            const auto now = Clock::now();
            if (now >= deadline) { outcome = Outcome::TimedOut; break; }
            if (ticket == waiters_.begin() && available() < busy_.size())
            {
                auto lease = occupy(outcome);
                waiters_.erase(ticket);
                changed_.notify_all();
                return lease;
            }
            // Recheck HTTP disconnects even when no slot changes during the wait.
            changed_.wait_until(lock, std::min(deadline, now + std::chrono::milliseconds(50)));
        }
        waiters_.erase(ticket);
        changed_.notify_all();
        return {};
    }

    State state() const
    {
        std::lock_guard lock(mutex_);
        return {static_cast<std::size_t>(std::count(busy_.begin(), busy_.end(), true)), waiters_.size()};
    }

    void stop()
    {
        std::lock_guard lock(mutex_);
        stopped_ = true;
        changed_.notify_all();
    }

private:
    using Clock = std::chrono::steady_clock;

    std::size_t available() const
    {
        return static_cast<std::size_t>(std::find(busy_.begin(), busy_.end(), false) - busy_.begin());
    }

    Lease occupy(Outcome &outcome)
    {
        const auto index = available();
        busy_[index] = true;
        outcome = Outcome::Acquired;
        return {*this, index};
    }

    void release(std::size_t index)
    {
        std::lock_guard lock(mutex_);
        busy_[index] = false;
        changed_.notify_all();
    }

    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<bool> busy_;
    std::list<Clock::time_point> waiters_;
    const std::size_t capacity_;
    const std::chrono::milliseconds timeout_;
    bool stopped_ = false;
};
}

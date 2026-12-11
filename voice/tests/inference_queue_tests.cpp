#include "server/inference_queue.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <thread>

namespace
{
using hmi::server::InferenceQueue;
using Outcome = InferenceQueue::Outcome;
using namespace std::chrono_literals;

void expect(bool condition, const char *message)
{
    if (!condition) throw std::runtime_error(message);
}

void await_queue(const InferenceQueue &queue, std::size_t count)
{
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (queue.state().queued != count)
    {
        expect(std::chrono::steady_clock::now() < deadline, "queue depth did not change");
        std::this_thread::sleep_for(1ms);
    }
}

bool never_disconnected() { return false; }

void verify_admission()
{
    InferenceQueue queue(2, 2, 5s);
    Outcome outcome;
    auto first = queue.acquire(never_disconnected, outcome);
    auto second = queue.acquire(never_disconnected, outcome);
    expect(first && second && first.index() != second.index() && queue.state().active == 2,
           "both slots should be exclusively occupied");

    const auto wait = [&] {
        Outcome queued_outcome;
        return queue.acquire(never_disconnected, queued_outcome);
    };
    std::optional<InferenceQueue::Lease> next;
    auto first_waiter = std::async(std::launch::async, [&] { next.emplace(wait()); });
    await_queue(queue, 1);
    auto second_waiter = std::async(std::launch::async, [&] { return static_cast<bool>(wait()); });
    await_queue(queue, 2);
    expect(!queue.acquire(never_disconnected, outcome) && outcome == Outcome::Full, "capacity was not enforced");

    const auto released_slot = first.index();
    first.reset();
    expect(first_waiter.wait_for(1s) == std::future_status::ready, "oldest waiter did not receive the slot");
    first_waiter.get();
    const auto handoff = queue.state();
    expect(next && *next && next->index() == released_slot && handoff.active == 2 && handoff.queued == 1 &&
           second_waiter.wait_for(0ms) == std::future_status::timeout,
           "waiters did not advance in order");
    next.reset();
    expect(second_waiter.wait_for(1s) == std::future_status::ready && second_waiter.get(),
           "second waiter failed to acquire a released slot");
    const auto state = queue.state();
    expect(state.active == 1 && state.queued == 0, "waiter left a slot or ticket behind");
}

void verify_timeout_and_stop()
{
    InferenceQueue queue(1, 1, 30ms);
    Outcome outcome;
    auto active = queue.acquire(never_disconnected, outcome);
    expect(!queue.acquire(never_disconnected, outcome) && outcome == Outcome::TimedOut && queue.state().queued == 0,
           "expired waiter did not leave the queue");
    queue.stop();
    active.reset();
    expect(!queue.acquire(never_disconnected, outcome) && outcome == Outcome::Stopped,
           "stopped queue admitted another request");
}

void verify_disconnect_and_shutdown()
{
    InferenceQueue queue(1, 1, 5s);
    Outcome outcome;
    auto active = queue.acquire(never_disconnected, outcome);
    std::atomic<bool> disconnected{false};
    const auto wait = [&] {
        Outcome queued_outcome;
        queue.acquire([&] { return disconnected.load(); }, queued_outcome);
        return queued_outcome;
    };
    auto cancelled = std::async(std::launch::async, wait);
    await_queue(queue, 1);
    disconnected = true;
    expect(cancelled.wait_for(1s) == std::future_status::ready && cancelled.get() == Outcome::Disconnected &&
           queue.state().queued == 0,
           "disconnected waiter did not free its place");

    disconnected = false;
    auto stopped = std::async(std::launch::async, wait);
    await_queue(queue, 1);
    queue.stop();
    expect(stopped.wait_for(1s) == std::future_status::ready && stopped.get() == Outcome::Stopped &&
           queue.state().active == 1 && queue.state().queued == 0,
           "shutdown did not wake waiters while leaving active inference to finish");
}
}

int main()
{
    try
    {
        verify_admission();
        verify_timeout_and_stop();
        verify_disconnect_and_shutdown();
    }
    catch (const std::exception &error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}

#pragma once

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace hmi::net
{
struct BleRelayNotice
{
    bool warning;
    std::string text;
};

class BleRelayProcess
{
public:
    BleRelayProcess(std::filesystem::path executable_directory, int port);
    ~BleRelayProcess();
    BleRelayProcess(const BleRelayProcess &) = delete;
    BleRelayProcess &operator=(const BleRelayProcess &) = delete;

    std::optional<BleRelayNotice> poll(bool relay_responding);

private:
    bool start(std::string &error);
    void stop() noexcept;

    std::filesystem::path executable_directory_;
    std::filesystem::path script_;
    std::filesystem::path log_;
    std::wstring device_;
    std::vector<std::filesystem::path> python_candidates_;
    std::size_t python_index_ = 0;
    int port_;
    void *process_ = nullptr;
    void *job_ = nullptr;
    void *shutdown_pipe_ = nullptr;
    bool configured_ = false;
    bool blocked_ = false;
    bool external_confirmed_ = false;
    bool warned_about_port_ = false;
    unsigned retry_seconds_ = 1;
    std::chrono::steady_clock::time_point next_poll_{};
    std::chrono::steady_clock::time_point occupied_since_{};
};
}

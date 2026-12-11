#pragma once

#include <filesystem>
#include <optional>
#include <string>

namespace hmi::app
{
struct LlamaServerOptions
{
    std::filesystem::path executable;
    std::filesystem::path weights;
    std::string alias;
    int gpu_layers;

    bool operator==(const LlamaServerOptions &) const = default;
};

// Owned by the assistant worker. The Windows job also cleans up on process exit.
class LlamaServer
{
public:
    LlamaServer() = default;
    ~LlamaServer();
    LlamaServer(const LlamaServer &) = delete;
    LlamaServer &operator=(const LlamaServer &) = delete;

    bool start(const LlamaServerOptions &options, std::string &error);
    void stop() noexcept;
    bool running() const noexcept;
    std::optional<bool> owns_loopback_listener() const;
    int port() const noexcept { return port_; }
    const std::string &api_key() const noexcept { return api_key_; }

private:
    LlamaServerOptions options_{};
    void *job_ = nullptr;
    void *process_ = nullptr;
    unsigned long process_id_ = 0;
    int port_ = 0;
    std::string api_key_;
};
}

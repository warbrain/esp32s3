#pragma once

#include <atomic>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace hmi::engine
{
class Client;

struct QwenChatMessage
{
    const char *role;
    std::string content;
};

struct QwenChatMetrics
{
    std::size_t prompt_tokens = 0;
    std::size_t generated_tokens = 0;
    double prefill_ms = 0;
    double first_token_ms = 0;
    double decode_ms = 0;
};

class QwenChatSession
{
public:
    QwenChatSession();
    ~QwenChatSession();

    // The assistant worker owns the session and closes it before Client closes.
    bool open(const Client &client, const std::filesystem::path &path, int threads,
              const std::atomic<bool> &stopping, std::string &error);
    bool ready() const noexcept;
    void close() noexcept;
    bool generate(std::span<const QwenChatMessage> messages, int max_tokens,
                  const std::function<bool()> &current,
                  const std::function<void(std::string_view)> &on_draft,
                  std::string &text, QwenChatMetrics &metrics, std::string &error);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}

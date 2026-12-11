#pragma once

#include "app/llama_server.hpp"
#include "engine/qwen_chat_session.hpp"
#include <atomic>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace hmi::base { class Logger; }

namespace hmi::app
{
enum class AssistantProvider { Local, DeepSeek };

struct AssistantOptions
{
    int port = 11434;
    std::string model;
    AssistantProvider provider = AssistantProvider::Local;
    std::string deepseek_model = "deepseek-flash";
    std::filesystem::path local_server, local_weights;
    int local_gpu_layers = 24;
};

bool valid_assistant_options(const AssistantOptions &options) noexcept;
bool assistant_provider_available(const AssistantOptions &options);
bool assistant_uses_native_model(const AssistantOptions &options) noexcept;

enum class AssistantBackendState { Unconfigured, ServiceUnavailable, ModelUnavailable, NativeModelFailed, Ready };

struct AssistantReply
{
    std::string text;
    std::string error;
    std::vector<std::string> choices;
};

// Wire payload for a tagged assistant result. An empty value falls back to text.
std::string assistant_choice_payload(std::uint32_t id, const AssistantReply &reply);

// One assistant worker owns the conversation. Cancellation can come from
// capture, link or shutdown threads.
class LocalAssistant
{
public:
    AssistantBackendState probe(const AssistantOptions &options, const engine::Client &client, int threads,
                                const std::atomic<bool> &stopping, base::Logger *logger);
    AssistantReply reply(const AssistantOptions &options, std::uint64_t session,
                         std::string_view prompt, const std::function<bool()> &is_current,
                         const std::function<void(std::string_view)> &on_draft = {},
                         base::Logger *logger = nullptr, std::uint64_t request_id = 0);
    void remember(std::uint64_t session, std::string_view prompt, std::string_view reply);
    void cancel();
    // Call after the assistant worker has stopped.
    void shutdown() noexcept;

private:
    struct Turn
    {
        std::string user;
        std::string assistant;
    };
    std::uint64_t session_ = 0;
    AssistantProvider provider_ = AssistantProvider::Local;
    std::deque<Turn> history_;
    LlamaServer local_server_;
    engine::QwenChatSession native_model_;
    std::mutex request_mutex_;
    std::shared_ptr<std::atomic<bool>> active_request_;
};
}

#include "engine/qwen_chat_session.hpp"

#include "engine/native_client.hpp"
#include "engine/native_diagnostics.hpp"

#include <audiocpp_chat.h>
#include <windows.h>

#include <array>
#include <vector>

namespace hmi::engine
{
struct QwenChatSession::Impl
{
    decltype(&audiocpp_chat_destroy) destroy = nullptr;
    decltype(&audiocpp_chat_generate) generate = nullptr;
    audiocpp_chat_t *handle = nullptr;

    ~Impl() { if (handle) destroy(handle); }
};

QwenChatSession::QwenChatSession() = default;
QwenChatSession::~QwenChatSession() = default;

bool QwenChatSession::open(const Client &client, const std::filesystem::path &path, int threads,
                           const std::atomic<bool> &stopping, std::string &error)
{
    close();
    error.clear();
    const auto module = static_cast<HMODULE>(client.module_handle());
    if (stopping.load()) return false;
    if (!module)
    {
        error = "native SDK is not open";
        return false;
    }

    auto next = std::make_unique<Impl>();
    const auto create = reinterpret_cast<decltype(&audiocpp_chat_create)>(GetProcAddress(module, "audiocpp_chat_create"));
    next->destroy = reinterpret_cast<decltype(next->destroy)>(GetProcAddress(module, "audiocpp_chat_destroy"));
    next->generate = reinterpret_cast<decltype(next->generate)>(GetProcAddress(module, "audiocpp_chat_generate"));
    if (!create || !next->destroy || !next->generate)
    {
        error = "native SDK is missing the GGML chat interface";
        return false;
    }

    const auto utf8 = path.u8string();
    std::array<char, 1024> native_error{};
    struct Startup { const std::atomic<bool> &stopping; } startup{stopping};
    const auto continue_loading = [](const char *, std::size_t, void *user) noexcept -> int
    {
        return !static_cast<const Startup *>(user)->stopping.load();
    };
    next->handle = create(reinterpret_cast<const char *>(utf8.c_str()), threads,
                          continue_loading, &startup, native_error.data(), native_error.size());
    if (!next->handle)
    {
        error = detail::native_diagnostic(native_error.data());
        return false;
    }
    if (stopping.load()) return false;
    impl_ = std::move(next);
    return true;
}

bool QwenChatSession::ready() const noexcept
{
    return impl_ != nullptr;
}

void QwenChatSession::close() noexcept
{
    impl_.reset();
}

bool QwenChatSession::generate(std::span<const QwenChatMessage> messages, int max_tokens,
                               const std::function<bool()> &current,
                               const std::function<void(std::string_view)> &on_draft,
                               std::string &text, QwenChatMetrics &metrics, std::string &error)
{
    text.clear();
    error.clear();
    metrics = {};
    if (!impl_)
    {
        error = "GGML chat model is not loaded";
        return false;
    }
    std::vector<audiocpp_chat_message_t> native_messages;
    native_messages.reserve(messages.size());
    for (const auto &message : messages)
        native_messages.push_back({message.role, message.content.c_str()});

    struct Stream
    {
        const std::function<bool()> &current;
        const std::function<void(std::string_view)> &on_draft;
        std::string &text;
        std::atomic<bool> failed{false};
    } stream{current, on_draft, text};
    const auto callback = [](const char *utf8, std::size_t size, void *user) noexcept -> int
    {
        auto &stream = *static_cast<Stream *>(user);
        try
        {
            if (stream.failed.load() || !stream.current()) return 0;
            if (utf8)
            {
                stream.text.assign(utf8, size);
                if (stream.on_draft) stream.on_draft(stream.text);
            }
            return 1;
        }
        catch (...)
        {
            stream.failed.store(true);
            return 0;
        }
    };
    audiocpp_chat_metrics_t native_metrics{};
    std::array<char, 1024> native_error{};
    const auto status = impl_->generate(impl_->handle, native_messages.data(), native_messages.size(), max_tokens,
                                        callback, &stream, &native_metrics, native_error.data(), native_error.size());
    metrics = {native_metrics.prompt_tokens, native_metrics.generated_tokens,
               native_metrics.prefill_ms, native_metrics.first_token_ms, native_metrics.decode_ms};
    if (stream.failed.load()) error = "failed to consume GGML chat output";
    else if (status < 0) error = detail::native_diagnostic(native_error.data());
    return status == 0 && !stream.failed.load();
}
}

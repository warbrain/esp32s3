#include "app/local_assistant.hpp"

#include "app/deepseek_http.hpp"
#include "base/logger.hpp"
#include "util/json_writer.hpp"

#include <httplib.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <iterator>
#include <span>
#include <thread>
#include <utility>

namespace hmi::app
{
namespace
{
using util::json::Value;
using namespace std::chrono_literals;

constexpr std::size_t max_turns = 6;
constexpr std::size_t max_prompt_bytes = 4096;
constexpr std::size_t max_http_bytes = 64 * 1024;
constexpr std::size_t max_reply_bytes = 768;
constexpr std::size_t max_question_bytes = 384;
constexpr std::size_t max_choice_bytes = 64;
constexpr auto read_timeout = 20s;
constexpr auto write_timeout = 2s;
constexpr auto request_timeout = 22s;
constexpr auto managed_request_timeout = 120s;
constexpr auto managed_start_timeout = 90s;
constexpr auto probe_timeout = 1s;
constexpr std::size_t managed_text_bytes = 3072;

// Winsock can leave a WSAPoll blocked after a local socket shutdown.
// Keep HTTP parsing in httplib and poll only this loopback request in short waits.
class AssistantStream final : public httplib::Stream
{
public:
    using Clock = std::chrono::steady_clock;

    AssistantStream(socket_t socket, Clock::time_point start, const std::atomic<bool> &cancelled,
                    std::chrono::seconds read_wait, std::chrono::seconds total_wait)
        : stream_(socket, read_wait.count(), 0, write_timeout.count(), 0, 0, start),
          deadline_(start + total_wait), read_wait_(read_wait), cancelled_(cancelled) {}

    bool is_readable() const override { return stream_.is_readable() && !cancelled_.load(); }
    bool wait_readable() const override { return is_readable() || wait_for(httplib::detail::select_read, read_wait_); }
    bool wait_writable() const override { return wait_for(httplib::detail::select_write, write_timeout); }
    bool is_peer_alive() const override { return stream_.is_peer_alive(); }

    ssize_t read(char *buffer, std::size_t size) override
    {
        if (!is_readable())
        {
            if (!wait_readable())
            {
                error_ = httplib::Error::Timeout;
                return -1;
            }
            stream_.set_readable_hint();
        }
        const auto result = stream_.read(buffer, size);
        error_ = stream_.get_error();
        return result;
    }

    ssize_t write(const char *buffer, std::size_t size) override
    {
        return wait_writable() ? httplib::detail::send_socket(socket(), buffer, size, CPPHTTPLIB_SEND_FLAGS) : -1;
    }

    void get_remote_ip_and_port(std::string &ip, int &port) const override { stream_.get_remote_ip_and_port(ip, port); }
    void get_local_ip_and_port(std::string &ip, int &port) const override { stream_.get_local_ip_and_port(ip, port); }
    socket_t socket() const override { return stream_.socket(); }
    time_t duration() const override { return stream_.duration(); }
    const char *buffered_data(std::size_t &size) const override { return stream_.buffered_data(size); }
    void consume_buffered(std::size_t size) override { stream_.consume_buffered(size); }

private:
    bool wait_for(ssize_t (*poll)(socket_t, time_t, time_t), std::chrono::seconds timeout) const
    {
        const auto expires = std::min(deadline_, Clock::now() + timeout);
        while (!cancelled_.load())
        {
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(expires - Clock::now());
            if (remaining <= 0ms) break;
            const auto ready = poll(socket(), 0, std::min(remaining, 50ms).count() * 1000);
            if (ready != 0) return ready > 0 && !cancelled_.load();
        }
        return false;
    }

    httplib::detail::SocketStream stream_;
    const Clock::time_point deadline_;
    const std::chrono::seconds read_wait_;
    const std::atomic<bool> &cancelled_;
};

class AssistantClient final : public httplib::ClientImpl
{
public:
    AssistantClient(int port, const std::atomic<bool> &cancelled,
                    std::chrono::seconds read_wait, std::chrono::seconds total_wait)
        : ClientImpl("127.0.0.1", port), cancelled_(cancelled), read_wait_(read_wait), total_wait_(total_wait)
    {
        set_max_timeout(total_wait);
        set_payload_max_length(max_http_bytes);
    }

private:
    bool process_socket(const Socket &socket, AssistantStream::Clock::time_point start,
                        std::function<bool(httplib::Stream &)> use_stream) override
    {
        AssistantStream stream(socket.sock, start, cancelled_, read_wait_, total_wait_);
        return !cancelled_.load() && use_stream(stream);
    }

    const std::atomic<bool> &cancelled_;
    const std::chrono::seconds read_wait_;
    const std::chrono::seconds total_wait_;
};

bool catalog_contains_model(const httplib::Result &models, std::string_view alias)
{
    Value catalog;
    if (!models || models->status != 200 || !util::json::parse(models->body, catalog)) return false;
    const auto *data = catalog.find("data");
    const auto *entries = data ? std::get_if<Value::Array>(&data->data) : nullptr;
    if (!entries) return false;
    return std::any_of(entries->begin(), entries->end(), [alias](const Value &entry) {
        const auto *id = entry.find("id");
        const auto *model = id ? std::get_if<std::string>(&id->data) : nullptr;
        return model && *model == alias;
    });
}

bool managed_model_ready(AssistantClient &probe, std::string_view alias, const std::string &api_key)
{
    const auto health = probe.Get("/health");
    if (!health || health->status != 200) return false;
    const auto unverified = probe.Get("/v1/models");
    if (!unverified || unverified->status != 401) return false;
    return catalog_contains_model(
        probe.Get("/v1/models", httplib::Headers{{"Authorization", "Bearer " + api_key}}), alias);
}

Value message(const char *role, std::string_view content)
{
    return Value(Value::Object{{"role", Value(role)}, {"content", Value(std::string(content))}});
}

std::string_view trim(std::string_view text)
{
    constexpr std::string_view space = " \r\n\t";
    const auto begin = text.find_first_not_of(space);
    return begin == std::string_view::npos ? std::string_view{} :
        text.substr(begin, text.find_last_not_of(space) - begin + 1);
}

bool valid_choices(std::span<const std::string> choices)
{
    if (choices.size() < 2 || choices.size() > 4) return false;
    for (std::size_t i = 0; i < choices.size(); ++i)
    {
        const auto &choice = choices[i];
        if (choice.size() > max_choice_bytes || trim(choice).empty() ||
            std::any_of(choice.begin(), choice.end(), [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; }) ||
            std::find(choices.begin(), choices.begin() + i, choice) != choices.begin() + i) return false;
    }
    return true;
}

std::string_view visible_reply(std::string_view text)
{
    auto reply = trim(text);
    if (reply.starts_with("<think>"))
    {
        const auto end = reply.find("</think>");
        if (end == std::string_view::npos) return {};
        reply = trim(reply.substr(end + 8));
    }
    return reply;
}

bool valid_text(std::string_view text)
{
    return !text.empty() &&
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0) > 0 &&
        std::none_of(text.begin(), text.end(), [](unsigned char ch) {
            return ch < 0x20 && ch != '\t' && ch != '\r' && ch != '\n';
        });
}

std::string_view bounded_reply_prefix(std::string_view reply)
{
    constexpr auto maximum = max_reply_bytes - std::string_view("…").size();
    if (reply.size() <= maximum) return reply;
    auto end = maximum;
    while (end > 0 && (static_cast<unsigned char>(reply[end]) & 0xc0) == 0x80) --end;
    return reply.substr(0, end);
}

void publish_reply_draft(std::string_view reply, const std::function<void(std::string_view)> &publish,
                         std::size_t &published)
{
    if (!publish) return;
    const auto visible = visible_reply(reply);
    // Wait for the final value when the reply is a choice, a code fence or a thinking tag.
    if (visible.empty() || visible.starts_with('<') || visible.starts_with('{') ||
        visible.starts_with('[') || visible.starts_with('`') || !valid_text(visible)) return;
    const auto draft = bounded_reply_prefix(visible);
    if (draft.size() > published)
    {
        publish(draft);
        published = draft.size();
    }
}

AssistantReply read_reply_text(std::string_view text, bool managed = false)
{
    auto reply = visible_reply(text);
    if (reply.empty() || (managed && std::string_view("<think>").starts_with(reply))) return {};
    if (reply.starts_with("```") && reply.ends_with("```"))
    {
        const auto newline = reply.find('\n');
        const auto kind = newline == std::string_view::npos ? std::string_view{} : trim(reply.substr(3, newline - 3));
        if (newline != std::string_view::npos && newline + 4 <= reply.size() && (kind.empty() || kind == "json"))
        {
            const auto unwrapped = trim(reply.substr(newline + 1, reply.size() - newline - 4));
            if (unwrapped.starts_with('{')) reply = unwrapped;
        }
    }
    if (!valid_text(reply)) return {};
    if (reply.starts_with('{'))
    {
        Value option_reply;
        if (util::json::parse(reply, option_reply))
        {
            const auto *question = option_reply.find("question");
            const auto *choices = option_reply.find("choices");
            const auto *caption = question ? std::get_if<std::string>(&question->data) : nullptr;
            const auto *items = choices ? std::get_if<Value::Array>(&choices->data) : nullptr;
            const auto *object = std::get_if<Value::Object>(&option_reply.data);
            if (caption && !trim(*caption).empty() && caption->size() <= max_question_bytes &&
                std::none_of(caption->begin(), caption->end(), [](unsigned char ch) { return ch < 0x20 || ch == 0x7f; }))
            {
                AssistantReply result{std::string(trim(*caption)), {}, {}};
                if (!object || object->size() != 2 || !items || items->size() < 2 || items->size() > 4) return result;
                for (const auto &entry : *items)
                {
                    const auto *label = std::get_if<std::string>(&entry.data);
                    if (!label) { result.choices.clear(); return result; }
                    result.choices.emplace_back(trim(*label));
                }
                if (!valid_choices(result.choices)) result.choices.clear();
                return result;
            }
        }
        if (managed) return {};
    }
    if (reply.size() <= max_reply_bytes) return {std::string(reply), {}, {}};
    return {std::string(bounded_reply_prefix(reply)).append("…"), {}, {}};
}

const Value *first_completion(const Value &response)
{
    const auto *choices = response.find("choices");
    const auto *list = choices ? std::get_if<Value::Array>(&choices->data) : nullptr;
    return list && !list->empty() ? &list->front() : nullptr;
}

AssistantReply read_reply(std::string_view body)
{
    Value response;
    if (!util::json::parse(body, response)) return {};
    const auto *choice = first_completion(response);
    const auto *message = choice ? choice->find("message") : nullptr;
    const auto *content = message ? message->find("content") : nullptr;
    const auto *text = content ? std::get_if<std::string>(&content->data) : nullptr;
    return text ? read_reply_text(*text) : AssistantReply{};
}

class AssistantEvents
{
public:
    AssistantEvents(const std::function<bool()> &current, const std::function<void(std::string_view)> &on_draft)
        : current_(current), on_draft_(on_draft) {}

    bool feed(std::string_view bytes)
    {
        if (bytes.size() > max_http_bytes - received_) return false;
        received_ += bytes.size();
        pending_.append(bytes);
        std::size_t start = 0;
        for (auto end = pending_.find('\n', start); end != std::string::npos; end = pending_.find('\n', start))
        {
            const auto line = std::string_view(pending_).substr(start, end - start);
            if (!current_() || !accept_line(line)) return false;
            start = end + 1;
        }
        pending_.erase(0, start);
        return true;
    }

    bool complete() const { return done_ && data_.empty() && trim(pending_).empty(); }
    AssistantReply reply() const { return read_reply_text(content_, true); }

private:
    bool accept_line(std::string_view line)
    {
        if (line.ends_with('\r')) line.remove_suffix(1);
        if (!line.empty())
        {
            if (line.starts_with("data:"))
            {
                if (done_) return false;
                line.remove_prefix(5);
                if (line.starts_with(' ')) line.remove_prefix(1);
                if (!data_.empty()) data_.push_back('\n');
                data_.append(line);
            }
            return true;
        }
        if (data_.empty()) return true;
        const bool accepted = accept_event(data_);
        data_.clear();
        return accepted;
    }

    bool accept_event(std::string_view data)
    {
        if (data == "[DONE]")
        {
            done_ = true;
            return true;
        }
        Value event;
        if (!util::json::parse(data, event) || event.find("error")) return false;
        const auto *choice = first_completion(event);
        const auto *delta = choice ? choice->find("delta") : nullptr;
        const auto *content = delta ? delta->find("content") : nullptr;
        const auto *part = content ? std::get_if<std::string>(&content->data) : nullptr;
        if (!part || part->empty()) return true;
        content_.append(*part);
        publish_reply_draft(content_, on_draft_, published_);
        return true;
    }

    const std::function<bool()> &current_;
    const std::function<void(std::string_view)> &on_draft_;
    std::string pending_, data_, content_;
    std::size_t received_ = 0;
    std::size_t published_ = 0;
    bool done_ = false;
};

AssistantReply read_managed_reply(AssistantClient &client, const std::string &payload,
    const std::function<bool()> &pending, const std::function<void(std::string_view)> &on_draft)
{
    AssistantEvents events(pending, on_draft);
    httplib::Request request;
    request.method = "POST";
    request.path = "/v1/chat/completions";
    request.body = payload;
    request.set_header("Content-Type", "application/json");
    request.set_header("Accept", "text/event-stream");
    request.response_handler = [&](const httplib::Response &response) {
        const auto type = response.get_header_value("Content-Type");
        return pending() && response.status == 200 &&
            trim(std::string_view(type).substr(0, type.find(';'))) == "text/event-stream";
    };
    request.content_receiver = [&](const char *bytes, std::size_t size, auto, auto) {
        return pending() && events.feed({bytes, size});
    };
    const auto response = client.send(request);
    if (!pending()) return {};
    if (!response || !events.complete()) return {{}, "本地助手回复中断"};
    auto reply = events.reply();
    return reply.text.empty() ? AssistantReply{{}, "本地助手未返回可用回复"} : std::move(reply);
}
}

std::string assistant_choice_payload(std::uint32_t id, const AssistantReply &reply)
{
    if (id == 0 || reply.text.empty() || reply.text.size() > max_question_bytes || !valid_choices(reply.choices))
        return {};
    Value::Array choices;
    for (const auto &choice : reply.choices) choices.emplace_back(choice);
    auto encoded = util::json::stringify(Value(Value::Object{
        {"id", Value(static_cast<double>(id))}, {"question", Value(reply.text)}, {"choices", Value(std::move(choices))}
    }));
    return encoded.size() <= max_reply_bytes ? encoded : std::string{};
}

bool valid_assistant_options(const AssistantOptions &options) noexcept
{
    const auto valid_model = [](std::string_view model) {
        return model.size() <= 128 && std::none_of(model.begin(), model.end(), [](unsigned char ch) {
            return ch <= 0x20 || ch == 0x7f;
        });
    };
    const bool managed = !options.local_server.empty();
    return options.port >= 1 && options.port <= 65535 && valid_model(options.model) &&
        !options.deepseek_model.empty() && valid_model(options.deepseek_model) &&
        (!managed || !options.local_weights.empty()) &&
        options.local_gpu_layers >= 0 && options.local_gpu_layers <= 100 &&
        (!managed || options.provider != AssistantProvider::Local ||
            (!options.model.empty() && options.model.find(',') == std::string::npos)) &&
        (options.provider == AssistantProvider::Local || options.provider == AssistantProvider::DeepSeek);
}

bool assistant_uses_native_model(const AssistantOptions &options) noexcept
{
    return options.provider == AssistantProvider::Local && options.local_server.empty() && !options.local_weights.empty();
}

bool assistant_provider_available(const AssistantOptions &options)
{
    if (!valid_assistant_options(options)) return false;
    if (options.provider == AssistantProvider::DeepSeek) return !detail::deepseek_api_key().empty();
    if (options.model.empty() && !assistant_uses_native_model(options)) return false;
    if (options.local_server.empty() && options.local_weights.empty()) return true;
    std::error_code error;
    if (!options.local_server.empty() && !std::filesystem::is_regular_file(options.local_server, error)) return false;
    return std::filesystem::is_regular_file(options.local_weights, error);
}

AssistantBackendState LocalAssistant::probe(const AssistantOptions &options, const engine::Client &client, int threads,
                                            const std::atomic<bool> &stopping, base::Logger *logger)
{
    if (assistant_uses_native_model(options))
    {
        if (native_model_.ready()) return AssistantBackendState::Ready;
        if (!assistant_provider_available(options)) return AssistantBackendState::ModelUnavailable;
        if (logger)
            logger->write(base::LogLevel::Info, "assistant", "event=ggml_model_loading backend=cpu threads=" + std::to_string(threads));
        const auto started = std::chrono::steady_clock::now();
        std::string error;
        bool loaded = false;
        try
        {
            loaded = native_model_.open(client, options.local_weights, threads, stopping, error);
        }
        catch (const std::exception &failure)
        {
            error = failure.what();
        }
        if (logger && !stopping.load())
        {
            const auto elapsed_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
            logger->write(loaded ? base::LogLevel::Info : base::LogLevel::Warning, "assistant",
                std::string("event=ggml_model_load finished=") + (loaded ? "ready" : "failed") +
                " load_ms=" + std::to_string(elapsed_ms) + (error.empty() ? "" : " error=" + error));
        }
        return loaded ? AssistantBackendState::Ready : AssistantBackendState::NativeModelFailed;
    }
    if (!assistant_provider_available(options)) return AssistantBackendState::Unconfigured;
    // The managed server starts on the first request. The online provider is
    // configured via its API key, with authentication checked on each request.
    if (options.provider == AssistantProvider::DeepSeek || !options.local_server.empty())
        return AssistantBackendState::Ready;
    if (stopping.load()) return AssistantBackendState::ServiceUnavailable;

    AssistantClient probe(options.port, stopping, probe_timeout, probe_timeout);
    probe.set_connection_timeout(250ms);
    const auto models = probe.Get("/v1/models");
    if (!models || models->status != 200) return AssistantBackendState::ServiceUnavailable;
    return catalog_contains_model(models, options.model) ? AssistantBackendState::Ready : AssistantBackendState::ModelUnavailable;
}

AssistantReply LocalAssistant::reply(const AssistantOptions &options, std::uint64_t session,
                                    std::string_view prompt, const std::function<bool()> &is_current,
                                    const std::function<void(std::string_view)> &on_draft,
                                    base::Logger *logger, std::uint64_t request_id)
{
    if (session != session_ || options.provider != provider_)
    {
        history_.clear();
        session_ = session;
        provider_ = options.provider;
    }
    if (!valid_assistant_options(options)) return {{}, "助手配置无效"};
    const bool deepseek = options.provider == AssistantProvider::DeepSeek;
    const bool managed = !deepseek && !options.local_server.empty();
    const bool native = assistant_uses_native_model(options);
    if (!deepseek && !native && options.model.empty())
        return {{}, "未配置本地助手模型"};
    const bool bounded_context = managed || native;
    if (prompt.empty() || prompt.size() > (bounded_context ? managed_text_bytes : max_prompt_bytes))
        return {{}, "助手问题为空或太长"};
    if (!is_current()) return {};
    const auto online_key = deepseek ? detail::deepseek_api_key() : std::wstring{};
    if (deepseek && online_key.empty()) return {{}, "未设置有效的 DEEPSEEK_API_KEY"};

    constexpr std::string_view system_prompt =
        "Answer directly in the user's language, as plain speech. Never quiz the user. "
        "Only when they explicitly request clickable buttons, return JSON with question and two to four choices.";
    Value::Array messages;
    std::vector<engine::QwenChatMessage> native_messages;
    const auto add_message = [&](const char *role, std::string_view content) {
        if (native) native_messages.push_back({role, std::string(content)});
        else messages.push_back(message(role, content));
    };
    add_message("system", system_prompt);
    auto begin = history_.begin();
    if (bounded_context)
    {
        auto remaining = managed_text_bytes - prompt.size();
        begin = history_.end();
        while (begin != history_.begin())
        {
            const auto previous = std::prev(begin);
            const auto bytes = previous->user.size() + previous->assistant.size();
            if (bytes > remaining) break;
            remaining -= bytes;
            begin = previous;
        }
    }
    for (auto turn = begin; turn != history_.end(); ++turn)
    {
        add_message("user", turn->user);
        add_message("assistant", turn->assistant);
    }
    add_message("user", prompt);

    const auto cancelled = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard lock(request_mutex_);
        active_request_ = cancelled;
    }
    struct ReleaseRequest
    {
        std::mutex &mutex;
        std::shared_ptr<std::atomic<bool>> &active;
        ~ReleaseRequest()
        {
            std::lock_guard lock(mutex);
            active.reset();
        }
    } release{request_mutex_, active_request_};
    const auto pending = [&] { return !cancelled->load() && is_current(); };
    if (!pending()) return {};

    if (native)
    {
        std::string text, error;
        engine::QwenChatMetrics metrics;
        std::size_t published = 0;
        const bool ok = native_model_.generate(native_messages, 96, pending, [&](std::string_view draft) {
            publish_reply_draft(draft, on_draft, published);
        }, text, metrics, error);
        const bool was_cancelled = !pending();
        if (logger)
            logger->write(ok || was_cancelled ? base::LogLevel::Info : base::LogLevel::Warning, "assistant",
                "event=ggml_reply request_id=" + std::to_string(request_id) +
                " status=" + (was_cancelled ? "cancelled" : ok ? "ok" : "failed") +
                " prompt_tokens=" + std::to_string(metrics.prompt_tokens) +
                " generated_tokens=" + std::to_string(metrics.generated_tokens) +
                " prefill_ms=" + std::to_string(metrics.prefill_ms) +
                " first_token_ms=" + std::to_string(metrics.first_token_ms) +
                " decode_ms=" + std::to_string(metrics.decode_ms) +
                (error.empty() ? "" : " error=" + error));
        if (was_cancelled) return {};
        if (!ok) return {{}, "本地模型生成失败"};
        auto reply = read_reply_text(text, true);
        return reply.text.empty() ? AssistantReply{{}, "本地模型未返回可用回复"} : std::move(reply);
    }

    Value::Object payload{
        {"model", Value(deepseek ? options.deepseek_model : options.model)}, {"messages", Value(std::move(messages))},
        {"stream", Value(managed)}, {"max_tokens", Value(managed ? 96.0 : 192.0)}
    };
    if (deepseek)
        payload.emplace("thinking", Value(Value::Object{{"type", Value("disabled")}}));
    const auto request = util::json::stringify(Value(std::move(payload)));

    std::string body;
    if (deepseek)
    {
        auto reply = detail::request_deepseek(request, online_key, max_http_bytes, pending);
        if (!pending()) return {};
        if (!reply) return {{}, "无法建立到 DeepSeek 的 HTTPS 连接"};
        if (reply->status == 401 || reply->status == 403) return {{}, "DeepSeek 鉴权失败"};
        if (reply->status == 429) return {{}, "DeepSeek 请求受限，请稍后重试"};
        if (reply->status != 200) return {{}, "DeepSeek 暂时不可用"};
        body = std::move(reply->body);
    }
    else
    {
        auto port = options.port;
        if (managed)
        {
            std::string error;
            if (!local_server_.start({options.local_server, options.local_weights, options.model, options.local_gpu_layers},
                    error)) return {{}, std::move(error)};
            port = local_server_.port();
            bool ready = false;
            const auto deadline = std::chrono::steady_clock::now() + managed_start_timeout;
            while (pending() && local_server_.running() && std::chrono::steady_clock::now() < deadline)
            {
                const auto owner = local_server_.owns_loopback_listener();
                // Restricted Windows processes can lack access to the TCP owner table.
                if (owner.value_or(true))
                {
                    AssistantClient probe(port, *cancelled, probe_timeout, probe_timeout);
                    probe.set_connection_timeout(250ms);
                    if (managed_model_ready(probe, options.model, local_server_.api_key()))
                    {
                        ready = true;
                        break;
                    }
                }
                std::this_thread::sleep_for(100ms);
            }
            if (!pending()) return {};
            const bool running = local_server_.running();
            if (!ready || !local_server_.owns_loopback_listener().value_or(true))
            {
                local_server_.stop();
                return {{}, running ? "等待本地模型启动超时" : "llama-server 启动后已退出"};
            }
        }
        AssistantClient client(port, *cancelled, managed ? managed_request_timeout : read_timeout,
                               managed ? managed_request_timeout : request_timeout);
        client.set_connection_timeout(1s);
        client.set_follow_location(false);
        if (managed)
        {
            client.set_bearer_token_auth(local_server_.api_key());
            return read_managed_reply(client, request, pending, on_draft);
        }
        const auto received = client.Post("/v1/chat/completions", httplib::Headers{}, request.size(),
            [&request, &pending](std::size_t offset, std::size_t bytes, httplib::DataSink &sink) {
                return pending() && sink.write(request.data() + offset, bytes);
            }, "application/json", [&body, &pending](const char *data, std::size_t bytes) {
                if (bytes > max_http_bytes - body.size() || !pending()) return false;
                body.append(data, bytes);
                return true;
            });
        if (!pending()) return {};
        if (!received || received->status != 200) return {{}, "本地助手暂时不可用"};
    }

    auto answer = read_reply(body);
    if (answer.text.empty())
        return {{}, deepseek ? "DeepSeek 未返回可用回复" : "本地助手未返回可用回复"};
    return answer;
}

void LocalAssistant::cancel()
{
    std::lock_guard lock(request_mutex_);
    if (active_request_) active_request_->store(true);
}

void LocalAssistant::shutdown() noexcept
{
    cancel();
    local_server_.stop();
    native_model_.close();
    history_.clear();
}

void LocalAssistant::remember(std::uint64_t session, std::string_view prompt, std::string_view reply)
{
    if (session != session_ || prompt.empty() || prompt.size() > max_prompt_bytes ||
        reply.empty() || reply.size() > max_reply_bytes) return;
    if (history_.size() == max_turns) history_.pop_front();
    history_.push_back({std::string(prompt), std::string(reply)});
}
}

#include "check.hpp"
#include "app/local_assistant.hpp"
#include "util/json_reader.hpp"

#include <httplib.h>

#include <windows.h>

#include <charconv>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <mutex>
#include <thread>

namespace
{
class AssistantFixture
{
public:
    AssistantFixture()
    {
        server_.Post("/v1/chat/completions", [this](const httplib::Request &request, httplib::Response &response) {
            std::unique_lock lock(mutex_);
            requests_.push_back(request.body);
            if (request.body.find("stall-response") != std::string::npos)
            {
                stalled_ = true;
                ready_.notify_all();
                ready_.wait_for(lock, std::chrono::seconds(4), [this] { return release_; });
            }
            if (request.body.find("duplicate-options") != std::string::npos)
                response.set_content(R"({"choices":[{"message":{"content":"{\"question\":\"想选哪一个？\",\"choices\":[\"A\",\"A\"]}"}}]})", "application/json");
            else if (request.body.find("valid-options") != std::string::npos)
                response.set_content(R"({"choices":[{"message":{"content":"{\"question\":\"想选哪一个？\",\"choices\":[\"音乐\",\"运动\"]}"}}]})", "application/json");
            else
                response.set_content(R"({"choices":[{"message":{"content":"<think>private</think> 测试回复。 "}}]})",
                    "application/json");
        });
        port = server_.bind_to_any_port("127.0.0.1");
        if (port > 0) worker_ = std::thread([this] { server_.listen_after_bind(); });
    }

    ~AssistantFixture()
    {
        release_response();
        if (!worker_.joinable()) return;
        server_.wait_until_ready();
        server_.stop();
        worker_.join();
    }

    std::vector<std::string> requests()
    {
        std::lock_guard lock(mutex_);
        return requests_;
    }

    bool wait_for_request()
    {
        std::unique_lock lock(mutex_);
        return ready_.wait_for(lock, std::chrono::seconds(2), [this] { return stalled_; });
    }

    void release_response()
    {
        std::lock_guard lock(mutex_);
        release_ = true;
        ready_.notify_all();
    }

    int port = 0;

private:
    httplib::Server server_;
    std::mutex mutex_;
    std::condition_variable ready_;
    bool stalled_ = false;
    bool release_ = false;
    std::vector<std::string> requests_;
    std::thread worker_;
};

class ManagedAssistantFiles
{
public:
    ManagedAssistantFiles()
    {
        directory_ = std::filesystem::temp_directory_path() /
            (L"voice managed assistant " + std::to_wstring(GetCurrentProcessId()) + L" " +
                std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directory(directory_);
        weights = directory_ / L"对话 model.gguf";
        invalid_server = directory_ / L"invalid llama.exe";
        constexpr char header[] = {'G', 'G', 'U', 'F', '\3', '\0', '\0', '\0'};
        std::ofstream(weights, std::ios::binary).write(header, sizeof(header));
    }

    ~ManagedAssistantFiles()
    {
        std::error_code error;
        std::filesystem::remove(weights, error);
        std::filesystem::remove(invalid_server, error);
        std::filesystem::remove(directory_, error);
    }

    std::filesystem::path weights, invalid_server;

private:
    std::filesystem::path directory_;
};

std::filesystem::path managed_fixture_path()
{
    std::wstring executable(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (length == 0 || length >= executable.size()) return {};
    executable.resize(length);
    return std::filesystem::path(executable).parent_path() / L"managed_llama_fixture.exe";
}
}

HMI_TEST(local_assistant_sends_only_committed_turns_to_the_loopback_model)
{
    using hmi::app::LocalAssistant;
    AssistantFixture fixture;
    CHECK(fixture.port > 0);
    if (fixture.port <= 0) return;
    const hmi::app::AssistantOptions options{fixture.port, "local-model"};
    const auto current = [] { return true; };
    LocalAssistant assistant;

    const auto first = assistant.reply(options, 1, "cancelled-question", current);
    CHECK(first.text == "测试回复。" && first.error.empty());
    const auto second = assistant.reply(options, 1, "first-question", current);
    CHECK(second.text == first.text);
    assistant.remember(1, "first-question", second.text);
    const auto third = assistant.reply(options, 1, "follow-up", current);
    CHECK(third.text == first.text);
    const auto reset = assistant.reply(options, 2, "after-reset", current);
    CHECK(reset.text == first.text);

    const auto requests = fixture.requests();
    CHECK(requests.size() == 4);
    if (requests.size() != 4) return;
    using hmi::util::json::Value;
    Value root;
    CHECK(hmi::util::json::parse(requests[2], root));
    const auto *model = root.find("model");
    const auto *messages = root.find("messages");
    const auto *items = messages ? std::get_if<Value::Array>(&messages->data) : nullptr;
    CHECK(model && std::get_if<std::string>(&model->data) && std::get<std::string>(model->data) == "local-model");
    CHECK(items && items->size() == 4);
    CHECK(requests[1].find("cancelled-question") == std::string::npos);
    CHECK(requests[2].find("first-question") != std::string::npos);
    CHECK(requests[2].find(first.text) != std::string::npos);
    CHECK(requests[2].find("private") == std::string::npos);
    CHECK(requests[3].find("first-question") == std::string::npos);
    CHECK(requests[3].find(first.text) == std::string::npos);
}

HMI_TEST(local_assistant_choices_are_bounded_and_have_plain_text_fallback)
{
    AssistantFixture fixture;
    CHECK(fixture.port > 0);
    if (fixture.port <= 0) return;
    const hmi::app::AssistantOptions options{fixture.port, "local-model"};
    const auto current = [] { return true; };
    hmi::app::LocalAssistant assistant;
    const auto reply = assistant.reply(options, 1, "valid-options", current);
    CHECK(reply.text == "想选哪一个？" && reply.choices.size() == 2);
    const auto payload = hmi::app::assistant_choice_payload(7, reply);
    CHECK(!payload.empty() && payload.size() <= 768);
    using hmi::util::json::Value;
    Value root;
    CHECK(hmi::util::json::parse(payload, root));
    const auto *id = root.find("id");
    CHECK(id && std::get_if<double>(&id->data) && std::get<double>(id->data) == 7);
    const auto invalid = assistant.reply(options, 1, "duplicate-options", current);
    CHECK(invalid.text == reply.text && invalid.choices.empty());
    CHECK(hmi::app::assistant_choice_payload(7, invalid).empty());
    CHECK(hmi::app::assistant_choice_payload(0, reply).empty());
}

HMI_TEST(local_assistant_is_optional_and_rejects_invalid_configuration)
{
    hmi::app::LocalAssistant assistant;
    const auto ready = [] { return true; };
    const auto inactive = [] { return false; };
    CHECK(hmi::app::valid_assistant_options({}));
    CHECK(!hmi::app::valid_assistant_options({0, "local-model"}));
    CHECK(!hmi::app::valid_assistant_options({11434, "bad model"}));
    CHECK(!assistant.reply({}, 0, "example", ready).error.empty());
    const auto cancelled = assistant.reply({11434, "local-model"}, 0, "example", inactive);
    CHECK(cancelled.text.empty() && cancelled.error.empty());
}

HMI_TEST(deepseek_is_explicit_and_cancelled_requests_never_start_transport)
{
    hmi::app::AssistantOptions options;
    CHECK(options.provider == hmi::app::AssistantProvider::Local);
    CHECK(!hmi::app::assistant_provider_available(options));
    options.model = "local-model";
    CHECK(hmi::app::assistant_provider_available(options));

    options.provider = hmi::app::AssistantProvider::DeepSeek;
    options.model.clear();
    CHECK(hmi::app::valid_assistant_options(options));
    CHECK(options.deepseek_model == "deepseek-flash");
    hmi::app::LocalAssistant assistant;
    const auto cancelled = assistant.reply(options, 1, "not sent", [] { return false; });
    CHECK(cancelled.text.empty() && cancelled.error.empty());
}

HMI_TEST(local_assistant_cancel_interrupts_a_stalled_provider_and_allows_the_next_request)
{
    AssistantFixture fixture;
    CHECK(fixture.port > 0);
    if (fixture.port <= 0) return;
    const hmi::app::AssistantOptions options{fixture.port, "local-model"};
    hmi::app::LocalAssistant assistant;
    const auto current = [] { return true; };
    auto pending = std::async(std::launch::async, [&] {
        return assistant.reply(options, 1, "stall-response", current);
    });
    CHECK(fixture.wait_for_request());
    assistant.cancel();
    const auto stopped = pending.wait_for(std::chrono::seconds(1));
    fixture.release_response();
    CHECK(stopped == std::future_status::ready);
    const auto cancelled = pending.get();
    CHECK(cancelled.text.empty() && cancelled.error.empty());
    const auto reply = assistant.reply(options, 2, "new request", current);
    CHECK(reply.text == "测试回复。" && reply.error.empty());
}

HMI_TEST(local_assistant_managed_model_uses_private_loopback_and_stops_its_own_process)
{
    ManagedAssistantFiles files;
    AssistantFixture explicit_server;
    CHECK(explicit_server.port > 0);
    if (explicit_server.port <= 0) return;
    hmi::app::AssistantOptions options{explicit_server.port, "managed-fixture"};
    options.local_server = managed_fixture_path();
    options.local_weights = files.weights;
    options.local_gpu_layers = 7;
    CHECK(std::filesystem::is_regular_file(options.local_server));
    CHECK(std::filesystem::is_regular_file(options.local_weights));
    CHECK(hmi::app::assistant_provider_available(options));

    hmi::app::LocalAssistant assistant;
    const auto current = [] { return true; };
    std::vector<std::string> drafts;
    const auto draft = [&](std::string_view text) { drafts.emplace_back(text); };
    const auto reply = assistant.reply(options, 1, "管理服务测试", current, draft);
    CHECK(reply.error.empty());
    CHECK(drafts.size() == 2);
    if (drafts.size() == 2)
    {
        CHECK(drafts.front() == "第一句。");
        CHECK(drafts.back() == reply.text);
    }
    constexpr std::string_view prefix = "第一句。 managed fixture ";
    std::string_view process_text(reply.text);
    if (!process_text.starts_with(prefix))
    {
        CHECK(process_text.starts_with(prefix));
        assistant.shutdown();
        return;
    }
    process_text.remove_prefix(prefix.size());
    DWORD pid = 0;
    const auto end = process_text.data() + process_text.size();
    const auto parsed = std::from_chars(process_text.data(), end, pid);
    const bool pid_valid = parsed.ec == std::errc{} && parsed.ptr == end && pid > 0;
    CHECK(pid_valid);
    const std::unique_ptr<void, decltype(&CloseHandle)> process(
        pid_valid ? OpenProcess(SYNCHRONIZE, FALSE, pid) : nullptr, &CloseHandle);
    CHECK(process != nullptr);
    if (process) CHECK(WaitForSingleObject(process.get(), 0) == WAIT_TIMEOUT);

    const auto reused = assistant.reply(options, 1, "管理服务测试", current);
    CHECK(reused.error.empty() && reused.text == reply.text);
    CHECK(explicit_server.requests().empty());
    assistant.shutdown();
    if (process) CHECK(WaitForSingleObject(process.get(), 2000) == WAIT_OBJECT_0);
}

HMI_TEST(local_assistant_managed_stream_holds_choices_and_drops_interrupted_replies)
{
    ManagedAssistantFiles files;
    hmi::app::AssistantOptions options{11434, "managed-fixture"};
    options.local_server = managed_fixture_path();
    options.local_weights = files.weights;
    options.local_gpu_layers = 7;
    hmi::app::LocalAssistant assistant;
    const auto current = [] { return true; };
    unsigned updates = 0;
    const auto draft = [&](std::string_view) { ++updates; };
    const auto choices = assistant.reply(options, 1, "管理选项测试", current, draft);
    CHECK(choices.error.empty() && choices.text == "选音乐还是运动？");
    CHECK((choices.choices == std::vector<std::string>{"音乐", "运动"}));
    CHECK(updates == 0);
    const auto malformed = assistant.reply(options, 1, "管理损坏选项", current, draft);
    CHECK(malformed.text.empty() && !malformed.error.empty());
    CHECK(updates == 0);

    const auto interrupted = assistant.reply(options, 1, "管理中断测试", current, draft);
    CHECK(interrupted.text.empty() && !interrupted.error.empty());
    CHECK(updates > 0);

    updates = 0;
    const auto cancelled = assistant.reply(options, 1, "管理服务测试", current, [&](std::string_view) {
        ++updates;
        assistant.cancel();
    });
    CHECK(cancelled.text.empty() && cancelled.error.empty());
    CHECK(updates == 1);
    const auto next = assistant.reply(options, 1, "管理服务测试", current);
    CHECK(!next.text.empty() && next.error.empty());
}

HMI_TEST(local_assistant_reports_invalid_managed_executable_without_using_the_external_server)
{
    ManagedAssistantFiles files;
    std::ofstream(files.invalid_server, std::ios::binary) << "invalid Windows executable";
    AssistantFixture explicit_server;
    CHECK(explicit_server.port > 0);
    if (explicit_server.port <= 0) return;
    hmi::app::AssistantOptions options{explicit_server.port, "managed-fixture"};
    options.local_server = files.invalid_server;
    options.local_weights = files.weights;

    hmi::app::LocalAssistant assistant;
    const auto reply = assistant.reply(options, 1, "管理服务测试", [] { return true; });
    CHECK(reply.text.empty());
    CHECK(reply.error == "llama-server 需要有效的 32 位或 64 位 Windows 可执行文件");
    CHECK(explicit_server.requests().empty());
    assistant.shutdown();
}

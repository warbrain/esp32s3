#include <httplib.h>

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <atomic>
#include <cwchar>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <string_view>

namespace
{
std::wstring_view option(std::span<wchar_t *> args, std::wstring_view name)
{
    for (std::size_t index = 0; index + 1 < args.size(); ++index)
        if (std::wstring_view(args[index]) == name) return args[index + 1];
    return {};
}
}

int main()
{
    int count = 0;
    const std::unique_ptr<wchar_t *, decltype(&LocalFree)> raw_args(
        CommandLineToArgvW(GetCommandLineW(), &count), &LocalFree);
    if (!raw_args || count < 2) return 2;
    const std::span args(raw_args.get() + 1, static_cast<std::size_t>(count - 1));
    const std::filesystem::path weights(option(args, L"--model"));
    const std::wstring port_text(option(args, L"--port"));
    const auto key = option(args, L"--api-key");
    wchar_t *end = nullptr;
    const long port = std::wcstol(port_text.c_str(), &end, 10);
    if (port < 1 || port > 65535 || *end != L'\0' || key.size() != 32 ||
        !std::all_of(key.begin(), key.end(), [](wchar_t ch) {
            return (ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f') || (ch >= L'A' && ch <= L'F');
        }) ||
        weights.filename() != L"对话 model.gguf" || !std::filesystem::is_regular_file(weights) ||
        option(args, L"--alias") != L"managed-fixture" || option(args, L"--host") != L"127.0.0.1" ||
        option(args, L"--ctx-size") != L"4096" || option(args, L"--parallel") != L"1" ||
        option(args, L"--gpu-layers") != L"7" || option(args, L"--threads") != L"8" ||
        option(args, L"--reasoning") != L"off" ||
        std::none_of(args.begin(), args.end(), [](const wchar_t *arg) { return std::wstring_view(arg) == L"--no-webui"; }))
        return 3;

    std::string authorization = "Bearer ";
    for (const wchar_t ch : key) authorization.push_back(static_cast<char>(ch));
    const auto authorized = [&](const httplib::Request &request, httplib::Response &response) {
        if (request.get_header_value_count("Authorization") == 1 &&
            request.get_header_value("Authorization") == authorization) return true;
        response.status = 401;
        return false;
    };
    std::atomic<bool> authenticated_model_probe = false;
    httplib::Server server;
    server.Get("/health", [](const httplib::Request &, httplib::Response &response) {
        response.set_content(R"({"status":"ok"})", "application/json");
    });
    server.Get("/v1/models", [&](const httplib::Request &request, httplib::Response &response) {
        if (!authorized(request, response)) return;
        authenticated_model_probe.store(true);
        response.set_content(R"({"data":[{"id":"managed-fixture"}]})", "application/json");
    });
    server.Post("/v1/chat/completions", [&](const httplib::Request &request, httplib::Response &response) {
        if (!authorized(request, response)) return;
        if (!authenticated_model_probe.load())
        {
            response.status = 503;
            return;
        }
        if (request.body.find(R"("model":"managed-fixture")") == std::string::npos ||
            request.body.find(R"("stream":true)") == std::string::npos ||
            request.get_header_value("Accept") != "text/event-stream")
        {
            response.status = 400;
            return;
        }
        const bool options = request.body.find("管理选项测试") != std::string::npos;
        const bool malformed = request.body.find("管理损坏选项") != std::string::npos;
        const bool interrupted = request.body.find("管理中断测试") != std::string::npos;
        if (!options && !malformed && !interrupted && request.body.find("管理服务测试") == std::string::npos)
        {
            response.status = 400;
            return;
        }
        const std::string answer = "managed fixture " + std::to_string(GetCurrentProcessId());
        std::string stream = ": ping\r\n\r\n";
        const auto part = [&](std::string_view escaped, std::string_view line_end = "\n") {
            stream += R"(data: {"choices":[{"delta":{"content":")";
            stream.append(escaped).append("\"}}]}").append(line_end).append(line_end);
        };
        if (options || malformed)
        {
            part("{\\\"question\\\":\\\"选音乐还是运动？\\\",");
            if (!malformed) part("\\\"choices\\\":[\\\"音乐\\\",\\\"运动\\\"]}");
        }
        else
        {
            part("<thi", "\r\n");
            part("nk>private</think> 第一句。");
            part(" " + answer);
            // Chat may deliver an optional usage event without a delta.
            stream += "data: {\"choices\":[]}\n\n";
        }
        if (!interrupted) stream += "data: [DONE]\n\n";
        response.set_chunked_content_provider("text/event-stream",
            [stream = std::move(stream)](std::size_t offset, httplib::DataSink &sink) {
                if (offset == stream.size()) { sink.done(); return true; }
                // Deliberately fragment the SSE lines and Chinese UTF-8 characters.
                return sink.write(stream.data() + offset, std::min<std::size_t>(7, stream.size() - offset));
            });
    });
    return server.listen("127.0.0.1", static_cast<int>(port)) ? 0 : 4;
}

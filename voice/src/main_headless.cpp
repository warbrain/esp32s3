#include "app/voice_runtime.hpp"
#include "engine/audio_duration.hpp"
#include "server/inference_http.hpp"
#include "server/inference_session.hpp"

#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

namespace
{
std::atomic<bool> stop_requested{false};
static_assert(std::atomic<bool>::is_always_lock_free);

void request_stop(int) noexcept { stop_requested.store(true, std::memory_order_relaxed); }

std::string environment(const char *name)
{
    const char *value = std::getenv(name);
    return value ? value : "";
}

std::filesystem::path model_path(const char *variable, const char *filename)
{
    if (const auto configured = environment(variable); !configured.empty()) return configured;
    const auto relative = std::filesystem::path("models") / filename;
    std::error_code error;
    if (std::filesystem::is_regular_file(relative, error)) return relative;
    const auto in_repo = "voice" / relative;
    return std::filesystem::is_regular_file(in_repo, error) ? in_repo : relative;
}

int number(std::string_view input, std::string_view name, int high, int low = 1)
{
    int result = 0;
    const auto [end, error] = std::from_chars(input.data(), input.data() + input.size(), result);
    if (error != std::errc{} || end != input.data() + input.size() || result < low || result > high)
        throw std::runtime_error(std::string(name) + " must be in " + std::to_string(low) + ".." + std::to_string(high));
    return result;
}

void help()
{
    std::cout <<
        "Usage: voice [--http] [--bind ADDRESS] [--port PORT] [--threads N] [--backend NAME]\n"
        "             [--inference-slots 1|2] [--inference-queue 0..4] [--inference-wait-ms N]\n"
        "             [--asr-model FILE] [--asr-lora PATH] [--vad-model FILE] [--max-audio-seconds N]\n"
        "             [--tts-model FILE] [--tts-family qwen3_tts|voxcpm2] [--tts-style TEXT]\n"
        "Voice serves ASR and TTS on 127.0.0.1:8080. The default backend is best.\n"
        "Defaults: one inference slot, four waiting requests, 30000 ms maximum queue wait.\n"
        "--threads sets the inference thread count per slot.\n"
        "HMI_HTTP_TOKEN is required for non-loopback binding.\n";
}
}

int main(int argc, char **argv)
{
    try
    {
        hmi::app::VoiceOptions voice;
        voice.backend = "best";
        voice.asr_model = model_path("HMI_ASR_MODEL", "asr.gguf");
        voice.tts_model = model_path("HMI_TTS_MODEL", "tts.gguf");
        hmi::server::HttpOptions options;
        std::size_t inference_slots = 1;
        options.bearer_token = environment("HMI_HTTP_TOKEN");
        options.allowed_origin = environment("HMI_HTTP_ORIGIN");

        for (int index = 1; index < argc; ++index)
        {
            const std::string_view argument(argv[index]);
            if (argument == "--help" || argument == "-h") { help(); return 0; }
            if (argument == "--http") continue;
            if (argument != "--bind" && argument != "--port" && argument != "--threads" && argument != "--backend" &&
                argument != "--inference-slots" && argument != "--inference-queue" && argument != "--inference-wait-ms" &&
                argument != "--asr-model" && argument != "--asr-lora" && argument != "--vad-model" &&
                argument != "--max-audio-seconds" &&
                argument != "--tts-model" && argument != "--tts-family" && argument != "--tts-style")
                throw std::runtime_error("unknown argument: " + std::string(argument));
            if (++index == argc || argv[index][0] == '\0')
                throw std::runtime_error(std::string(argument) + " requires a value");
            const std::string_view value(argv[index]);
            if (argument == "--bind") options.host = value;
            else if (argument == "--port") options.port = number(value, argument, 65535);
            else if (argument == "--threads") voice.threads = number(value, argument, 256);
            else if (argument == "--inference-slots") inference_slots = static_cast<std::size_t>(number(value, argument, 2));
            else if (argument == "--inference-queue") options.inference_queue = static_cast<std::size_t>(number(value, argument, 4, 0));
            else if (argument == "--inference-wait-ms")
                options.inference_wait = std::chrono::milliseconds(number(value, argument, 120000));
            else if (argument == "--backend") voice.backend = value;
            else if (argument == "--asr-model") voice.asr_model = value;
            else if (argument == "--asr-lora") voice.asr_lora = value;
            else if (argument == "--vad-model") voice.vad_model = value;
            else if (argument == "--max-audio-seconds")
                voice.maximum_audio_seconds = number(value, argument, hmi::engine::kMaximumAudioSeconds);
            else if (argument == "--tts-model") voice.tts_model = value;
            else if (argument == "--tts-family") voice.tts_model_family = value;
            else if (argument == "--tts-style") voice.tts_voxcpm2_style = value;
        }

        // Keep workers available for health checks and overload replies while inference is saturated.
        options.workers = inference_slots + options.inference_queue + 2;
        std::string error;
        std::vector<std::unique_ptr<hmi::server::InferenceSession>> sessions;
        std::vector<hmi::server::InferenceSession *> endpoints;
        for (std::size_t index = 0; index < inference_slots; ++index)
        {
            auto session = std::make_unique<hmi::server::InferenceSession>();
            if (!session->open(voice, &error)) throw std::runtime_error(error);
            endpoints.push_back(session.get());
            sessions.push_back(std::move(session));
        }
        hmi::server::HttpServer server(std::move(endpoints), options);
        if (!server.bind(&error)) throw std::runtime_error(error);

        std::signal(SIGINT, request_stop);
        std::signal(SIGTERM, request_stop);
        std::jthread shutdown([&server](std::stop_token done) {
            while (!done.stop_requested())
            {
                if (stop_requested.load(std::memory_order_relaxed))
                {
                    server.stop();
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(25));
            }
        });
        std::cout << "Voice HTTP inference | " << options.host << ':' << options.port
                  << " | slots=" << inference_slots << " queue=" << options.inference_queue
                  << " wait_ms=" << options.inference_wait.count() << std::endl;
        return server.listen() || stop_requested.load(std::memory_order_relaxed) ? 0 : 1;
    }
    catch (const std::exception &error)
    {
        std::cerr << "voice: " << error.what() << '\n';
        return 1;
    }
}

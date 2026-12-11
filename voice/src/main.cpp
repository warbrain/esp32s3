#include "app/settings.hpp"
#include "app/capture_hud.hpp"
#include "app/dictation_text.hpp"
#include "app/voice_archive.hpp"
#include "app/voice_runtime.hpp"
#include "base/config.hpp"
#include "base/project_paths.hpp"
#include "engine/speaker_profile.hpp"
#include "net/audio_link.hpp"
#include "net/ble_relay_process.hpp"
#include "server/inference_http.hpp"
#include "server/inference_session.hpp"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace
{
    using namespace std::chrono_literals;
    using hmi::app::SpeakerMode;

    std::atomic_bool stop_requested = false;

    BOOL WINAPI console_signal(DWORD signal)
    {
        if (signal != CTRL_C_EVENT && signal != CTRL_BREAK_EVENT)
            return FALSE;
        stop_requested.store(true);
        return TRUE;
    }

    struct LaunchOptions
    {
        bool http = false;
        bool help = false;
        bool ble = false;
        bool history = false;
        bool verbose = false;
        bool delete_speaker_profile = false;
        bool delete_whisper_speaker_profile = false;
        bool replace_speaker_profile = false;
        bool enroll_whisper_speaker = false;
        bool target_speaker = false;
        bool echo_cancel = false;
        SpeakerMode speaker_mode = SpeakerMode::Disabled;
        hmi::server::HttpOptions server;
    };

    std::string environment(const char *name)
    {
        char *value = nullptr;
        std::size_t size = 0;
        if (_dupenv_s(&value, &size, name) != 0 || !value)
            return {};
        const std::unique_ptr<char, decltype(&std::free)> owned(value, &std::free);
        return value;
    }

    LaunchOptions parse_arguments(int argc, char **argv)
    {
        LaunchOptions options;
        bool changed_http_address = false;
        for (int index = 1; index < argc; ++index)
        {
            const std::string_view argument(argv[index]);
            if (argument == "--help" || argument == "-h")
                options.help = true;
            else if (argument == "--http")
                options.http = true;
            else if (argument == "--ble" || _stricmp(argv[index], "ble") == 0)
                options.ble = true;
            else if (argument == "--history")
                options.history = true;
            else if (argument == "--verbose")
                options.verbose = true;
            else if (argument == "--delete-speaker-profile")
                options.delete_speaker_profile = true;
            else if (argument == "--delete-whisper-speaker-profile")
                options.delete_whisper_speaker_profile = true;
            else if (argument == "--replace-speaker-profile")
                options.replace_speaker_profile = true;
            else if (argument == "--target-speaker")
                options.target_speaker = true;
            else if (argument == "--echo-cancel")
                options.echo_cancel = true;
            else if (argument == "--enroll-speaker" || argument == "--enroll-whisper-speaker" ||
                     argument == "--speaker-shadow")
            {
                const auto mode = argument == "--speaker-shadow" ? SpeakerMode::Shadow : SpeakerMode::Enroll;
                const bool whisper = argument == "--enroll-whisper-speaker";
                if (options.speaker_mode != SpeakerMode::Disabled &&
                    (options.speaker_mode != mode || options.enroll_whisper_speaker != whisper))
                    throw std::runtime_error("choose one of --enroll-speaker, --enroll-whisper-speaker, or --speaker-shadow");
                options.speaker_mode = mode;
                options.enroll_whisper_speaker = whisper;
            }
            else if (argument == "--esp32-host")
                throw std::runtime_error("--esp32-host has been removed. Use voice for Wi-Fi QUIC, or voice BLE for Bluetooth.");
            else if (argument == "--esp32-port")
                throw std::runtime_error("--esp32-port has been removed. Configure audio.quic.port or audio.ble_relay_port in config/app.yaml.");
            else if (argument == "--bind" || argument == "--port")
            {
                if (++index == argc || argv[index][0] == '\0')
                    throw std::runtime_error(std::string(argument) + " requires a value");
                const std::string_view value(argv[index]);
                if (argument == "--bind")
                    options.server.host = value;
                else
                {
                    int port = 0;
                    const auto parsed = std::from_chars(value.data(), value.data() + value.size(), port);
                    if (parsed.ec != std::errc{} || parsed.ptr != value.data() + value.size() ||
                        port < 1 || port > 65535)
                        throw std::runtime_error(std::string(argument) + " must be an integer from 1 to 65535");
                    options.server.port = port;
                }
                changed_http_address = true;
            }
            else
                throw std::runtime_error("unknown argument: " + std::string(argument));
        }
        if (options.history && argc != 2)
            throw std::runtime_error("--history must be used on its own");
        if (options.delete_speaker_profile && argc != 2)
            throw std::runtime_error("--delete-speaker-profile must be used on its own");
        if (options.delete_whisper_speaker_profile && argc != 2)
            throw std::runtime_error("--delete-whisper-speaker-profile must be used on its own");
        if (options.replace_speaker_profile && options.speaker_mode != SpeakerMode::Enroll)
            throw std::runtime_error("--replace-speaker-profile requires --enroll-speaker or --enroll-whisper-speaker");
        if (options.speaker_mode != SpeakerMode::Disabled && options.http)
            throw std::runtime_error("speaker modes require ESP32-S3 capture without --http");
        if (options.target_speaker && (options.http || options.speaker_mode != SpeakerMode::Disabled))
            throw std::runtime_error("--target-speaker requires ESP32-S3 dictation without speaker evaluation or enrollment");
        if (options.echo_cancel && (options.http || options.speaker_mode != SpeakerMode::Disabled))
            throw std::runtime_error("--echo-cancel requires ESP32-S3 dictation without speaker evaluation or enrollment");
        if (changed_http_address && !options.http)
            throw std::runtime_error("--bind and --port require --http");
        if (options.http && options.ble)
            throw std::runtime_error("BLE requires ESP32-S3 mode");
        options.server.bearer_token = environment("HMI_HTTP_TOKEN");
        options.server.allowed_origin = environment("HMI_HTTP_ORIGIN");
        return options;
    }

    hmi::app::Settings load_settings()
    {
        const auto directory = hmi::app::executable_directory();
        auto settings = hmi::app::default_settings(directory);
        auto file = hmi::app::settings_path();
        std::string error;
        if (!hmi::base::resolve_project_path(file, directory, file, &error))
            throw std::runtime_error("invalid voice configuration path: " + error);
        const bool default_file = file == std::filesystem::weakly_canonical(directory / "config/app.yaml");
        if (!std::filesystem::exists(file) && default_file &&
            !hmi::app::write_default_settings(file, settings, directory, &error))
            throw std::runtime_error("cannot create voice configuration: " + error);

        hmi::base::Config config;
        if (!config.load(file, &error) || !hmi::app::read_settings(config, directory, settings, &error) ||
            !hmi::app::validate_settings_paths(settings, file, directory, &error))
            throw std::runtime_error("cannot load voice configuration: " + error);
        return settings;
    }

    std::string executable_sha256()
    {
        wchar_t path[32768]{};
        const DWORD length = GetModuleFileNameW(nullptr, path, static_cast<DWORD>(std::size(path)));
        if (!length || length == std::size(path)) return "unavailable";
        const auto raw_file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (raw_file == INVALID_HANDLE_VALUE) return "unavailable";
        const std::unique_ptr<void, decltype(&CloseHandle)> file(raw_file, CloseHandle);
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file.get(), &size) || size.QuadPart <= 0 || size.QuadPart > MAXDWORD)
            return "unavailable";
        const std::unique_ptr<void, decltype(&CloseHandle)> mapping(
            CreateFileMappingW(file.get(), nullptr, PAGE_READONLY, 0, 0, nullptr), CloseHandle);
        if (!mapping) return "unavailable";
        const std::unique_ptr<void, decltype(&UnmapViewOfFile)> bytes(
            MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, 0), UnmapViewOfFile);
        if (!bytes) return "unavailable";

        BCRYPT_ALG_HANDLE algorithm = nullptr;
        if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0)))
            return "unavailable";
        std::array<UCHAR, 32> digest{};
        const auto status = BCryptHash(algorithm, nullptr, 0, static_cast<PUCHAR>(bytes.get()),
                                       static_cast<ULONG>(size.QuadPart), digest.data(), static_cast<ULONG>(digest.size()));
        BCryptCloseAlgorithmProvider(algorithm, 0);
        if (!BCRYPT_SUCCESS(status)) return "unavailable";

        constexpr char hex[] = "0123456789abcdef";
        std::string result;
        result.reserve(digest.size() * 2);
        for (const auto byte : digest)
        {
            result.push_back(hex[byte >> 4]);
            result.push_back(hex[byte & 0x0f]);
        }
        return result;
    }

    std::string console_line(std::string_view value)
    {
        std::string line(value);
        for (char &character : line)
        {
            const auto byte = static_cast<unsigned char>(character);
            if (byte < 0x20 || byte == 0x7f)
                character = ' ';
        }
        return line;
    }

    int run_board(hmi::app::VoiceOptions options, hmi::base::Logger &logger)
    {
        // The current board switch, sent with the link heartbeat, owns readback.
        options.tts_enabled = false;
        options.tts_prewarm = false;
        const bool enrolling = options.speaker_mode == SpeakerMode::Enroll;
        const bool speaker_only = options.speaker_mode != SpeakerMode::Disabled;
        if (!speaker_only && (options.save_capture_samples || options.save_asr_samples))
        {
            const auto started = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            std::error_code directory_error;
            std::filesystem::create_directories(options.audio_sample_directory, directory_error);
            if (!directory_error)
            {
                options.audio_sample_directory /= "run-" + std::to_string(started) + "-" + std::to_string(GetCurrentProcessId());
                if (!std::filesystem::create_directory(options.audio_sample_directory, directory_error) && !directory_error)
                    directory_error = std::make_error_code(std::errc::file_exists);
            }
            if (directory_error)
            {
                options.save_capture_samples = options.save_asr_samples = false;
                const auto message = "Cannot create the audio samples directory. WAV recording disabled. " + directory_error.message();
                std::fprintf(stderr, "[audio samples] %s\n", message.c_str());
                logger.write(hmi::base::LogLevel::Warning, "capture", message);
            }
            else
            {
                const auto output = options.audio_sample_directory.u8string();
                std::printf("[audio samples] Local test recording enabled (capture=%s, recognition=%s) | %s\n",
                            options.save_capture_samples ? "on" : "off", options.save_asr_samples ? "on" : "off",
                            reinterpret_cast<const char *>(output.c_str()));
            }
        }
        else
            options.save_capture_samples = options.save_asr_samples = false;
        options.allow_terminal_input = !speaker_only;
        options.allow_wechat_input = !speaker_only;
        const auto &audio = options.audio_source;
        const bool using_relay = !audio.use_quic;
        std::printf("[startup] voice | ESP32-S3 %s | %s %s:%d\n",
                    enrolling ? "voice registration" : speaker_only ? "voice evaluation"
                                                                    : "voice dictation",
                    using_relay ? "BLE forwarding" : "Wi-Fi QUIC",
                    using_relay ? hmi::net::kBleRelayHost : audio.quic_bind.c_str(),
                    using_relay ? audio.ble_relay_port : audio.quic_port);
        if (enrolling)
            std::puts(options.enroll_whisper_speaker
                ? "[mode] Whisper enrollment. In a quiet setting, record 3 segments of your usual whisper, each 3–6 seconds, with brief pauses."
                : "[mode] Only collecting enrollment audio. Record 3 segments of natural speech, each 3–6 seconds, with brief pauses between segments.");
        else if (speaker_only)
            std::puts("[mode] Only collecting evaluation audio. Console displays comparison results with registered speaker profiles.");
        else if (options.echo_cancel)
            std::puts("[mode] Eliminate local playback echo. Transcribe and write after each recording segment ends.");
        else
            std::puts("[mode] Supported input fields will update drafts in real-time. Enable 'Voice Readout' on the watch to hear playback.");
        if (!speaker_only && options.target_speaker.enabled)
            std::puts("[mode] Target speaker requested for final transcription. Use this mode for overlapping speech. "
                      "To disable it, set voice.target_speaker.mode to off and start Voice without --target-speaker.");
        if (options.allow_wechat_input && options.allow_terminal_input)
            std::puts("[input] WeChat and Windows Terminal compatibility enabled. Please click the target input field or terminal pane first.");
        else if (options.allow_wechat_input)
            std::puts("[input] WeChat compatibility enabled. Please click the WeChat input field to write.");
        std::puts("[action] Press Ctrl+C to exit");
        std::fflush(stdout);
        hmi::net::BleRelayProcess relay(hmi::app::executable_directory(), audio.ble_relay_port);
        const auto check_relay = [&relay, &logger](bool responding)
        {
            if (const auto notice = relay.poll(responding))
            {
                std::printf("[BLE] %s\n", console_line(notice->text).c_str());
                logger.write(notice->warning ? hmi::base::LogLevel::Warning : hmi::base::LogLevel::Info,
                             "ble_relay", notice->text);
            }
        };
        if (using_relay)
            check_relay(false);
        hmi::app::VoiceRuntime runtime(&logger);
        std::string error;
        if (!runtime.start(options, &error))
            throw std::runtime_error(error);
        hmi::app::CaptureHud capture_hud;

        auto next_status = std::chrono::steady_clock::now();
        std::string status;
        std::string preview;
        std::string_view connection_status;
        bool tts_enabled = false;
        bool tts_busy = false;
        bool model_reported = false;
        std::uint64_t request_id = 0;
        hmi::app::VoiceLinkCapture reported_link;
        std::deque<std::uint64_t> printed_finals;
        const auto print_final = [&printed_finals](std::uint64_t id, std::string_view value)
        {
            if (id == 0 || value.empty() ||
                std::find(printed_finals.begin(), printed_finals.end(), id) != printed_finals.end())
                return;
            printed_finals.push_back(id);
            if (printed_finals.size() > 64)
                printed_finals.pop_front();
            std::printf("[transcription #%llu] %s\n", static_cast<unsigned long long>(id), console_line(value).c_str());
        };
        const auto starting_view = runtime.snapshot();
        std::uint64_t last_event = starting_view.recent.empty() ? 0 : starting_view.recent.back().sequence;
        int result = enrolling ? 1 : 0;
        while (!stop_requested.load())
        {
            if (!speaker_only)
                capture_hud.update(runtime.capture_hud_state());
            runtime.tick();
            const auto now = std::chrono::steady_clock::now();
            if (now >= next_status)
            {
                next_status = now + 100ms;
                auto snapshot = runtime.snapshot();
                if (using_relay)
                    check_relay(snapshot.board_relay_connected);
                if (snapshot.status != status)
                {
                    status = std::move(snapshot.status);
                    std::printf("[status] %s\n", console_line(status).c_str());
                }
                if (!model_reported && snapshot.model_ready)
                {
                    model_reported = true;
                    std::printf("[model] %s%s | %d threads\n", speaker_only ? "" : "Qwen3-ASR | ",
                                snapshot.backend.c_str(), snapshot.inference_threads);
                }
                const std::string_view connection = snapshot.board_connected ? "board connected" : !using_relay                 ? "waiting for board connection"
                                                                                               : snapshot.board_relay_connected ? "BLE relay ready, waiting for watch to connect"
                                                                                                                                : "waiting for local BLE relay";
                if (std::exchange(connection_status, connection) != connection)
                    std::printf("[connection] %s\n", connection.data());
                if (!speaker_only && std::exchange(tts_enabled, snapshot.tts_enabled) != snapshot.tts_enabled)
                    std::puts(tts_enabled ? "[mode] transcribe and read aloud" : "[mode] transcribe only");

                if (request_id != snapshot.transcription_request_id)
                {
                    request_id = snapshot.transcription_request_id;
                    preview.clear();
                    if (request_id != 0)
                        std::printf("[recording #%llu] started\n", static_cast<unsigned long long>(request_id));
                }
                const auto &link = snapshot.link_capture;
                if (reported_link.request_id != link.request_id)
                {
                    reported_link = {};
                    reported_link.request_id = link.request_id;
                }
                if (link.request_id != 0 && (link.end_report != reported_link.end_report ||
                                             link.missing_frames != reported_link.missing_frames || link.decode_errors != reported_link.decode_errors))
                {
                    std::printf("[link #%llu] received %llu frames, missing %llu frames (%llu ms), concealed %llu frames, decode errors %llu, I2S overflows %llu\n",
                                static_cast<unsigned long long>(link.request_id), static_cast<unsigned long long>(link.received_frames),
                                static_cast<unsigned long long>(link.missing_frames), static_cast<unsigned long long>(link.missing_frames * 20),
                                static_cast<unsigned long long>(link.concealed_frames), static_cast<unsigned long long>(link.decode_errors),
                                static_cast<unsigned long long>(link.dma_overflows));
                    reported_link = link;
                }
                if (!speaker_only && request_id != 0 && !snapshot.last_transcript.empty())
                {
                    const auto text = hmi::app::clean_dictation(snapshot.last_transcript);
                    if (snapshot.transcript_final && !snapshot.awaiting_release)
                        print_final(request_id, text);
                    else if (!snapshot.transcript_final && !text.empty())
                    {
                        auto rendered = console_line(text);
                        if (preview != rendered)
                        {
                            preview = std::move(rendered);
                            std::printf("[preview #%llu] %s\n", static_cast<unsigned long long>(request_id), preview.c_str());
                        }
                    }
                }
                if (!speaker_only && !std::exchange(tts_busy, snapshot.tts_busy) && tts_busy)
                    std::puts("[tts] preparing and sending voice to board");
                for (const auto &event : snapshot.recent)
                {
                    if (event.sequence <= last_event)
                        continue;
                    last_event = event.sequence;
                    const auto id = static_cast<unsigned long long>(event.request_id);
                    if (!speaker_only)
                        print_final(event.request_id, event.transcript);
                    if (event.action == "text")
                    {
                        if (!event.ok || event.cancelled || event.skipped)
                            std::printf("[input #%llu] write incomplete | %s\n", id, console_line(event.detail).c_str());
                        else
                            std::printf("[input #%llu] %s | %s\n", id,
                                        event.input_delivery == "verified" ? "verified" : "sent",
                                        console_line(event.detail).c_str());
                    }
                    else if (event.cancelled || !event.ok || event.skipped)
                        std::printf("[result #%llu] %s\n", id, console_line(event.detail).c_str());
                    else if (event.action == "speak")
                        std::printf("[speak #%llu] synthesis complete, voice submitted for playback on board | %.0f ms\n", id, event.tts_ms);
                    if (event.action != "speak" && event.asr_ms >= 0)
                        std::printf("[asr #%llu] %.0f ms\n", id, event.asr_ms);
                }
                std::fflush(stdout);
                if (snapshot.speaker_finished)
                {
                    result = snapshot.speaker_succeeded ? 0 : 1;
                    break;
                }
                if (!snapshot.model_ready && (snapshot.state == hmi::app::VoiceState::Unavailable ||
                                              snapshot.state == hmi::app::VoiceState::Error))
                {
                    result = 1;
                    break;
                }
            }
            std::this_thread::sleep_for(20ms);
        }
        capture_hud.update({});
        runtime.stop();
        return result;
    }

    int run_http(const hmi::app::VoiceOptions &voice, const hmi::server::HttpOptions &options)
    {
        std::string error;
        hmi::server::InferenceSession inference;
        if (!inference.open(voice, &error))
            throw std::runtime_error(error);
        hmi::server::HttpServer server(inference, options);
        if (!server.bind(&error))
            throw std::runtime_error(error);
        std::printf("HTTP inference | %s:%d | Ctrl+C to stop\n", options.host.c_str(), options.port);
        std::fflush(stdout);
        std::jthread shutdown([&server](const std::stop_token &done)
                              {
        while (!done.stop_requested())
        {
            if (stop_requested.load())
            {
                server.stop();
                break;
            }
            std::this_thread::sleep_for(50ms);
        } });
        return server.listen() || stop_requested.load() ? 0 : 1;
    }
}

int main(int argc, char **argv)
{
    SetErrorMode(GetErrorMode() | SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);
    SetConsoleOutputCP(CP_UTF8);
    try
    {
        const auto launch = parse_arguments(argc, argv);
        if (launch.help)
        {
            std::puts("voice [BLE]\n"
                      "voice --history\n"
                      "voice [BLE] [--verbose] [--target-speaker]\n"
                      "voice [BLE] (--enroll-speaker | --enroll-whisper-speaker | --speaker-shadow)\n"
                      "voice --delete-speaker-profile | --delete-whisper-speaker-profile\n"
                      "voice --http [--bind address] [--port number] [--verbose]\n"
                      "BLE (or --ble) starts or reuses the local BLE relay.\n"
                      "audio.transport in config/app.yaml selects Wi-Fi QUIC (default) or BLE.\n"
                      "--history prints the completed local transcript and assistant archive as UTF-8 JSON Lines.\n"
                      "--echo-cancel opts into playback echo cancellation and requires an enrolled speaker.\n"
                      "--enroll-speaker captures three clips for the current Windows user's encrypted profile.\n"
                      "--enroll-whisper-speaker captures three quiet whisper clips for a separate encrypted profile.\n"
                      "--replace-speaker-profile permits replacing the selected enrollment profile.\n"
                      "--target-speaker enables final track selection for this session, using settings in voice.target_speaker.\n"
                      "--speaker-shadow captures audio for speaker verification scores in the console.\n"
                      "Speaker enrollment and evaluation are separate from dictation and readback.\n"
                      "Stop enrollment or speaker evaluation before deleting its profile.\n"
                      "A deleted whisper profile is dropped for subsequent transcription recordings.\n"
                      "--verbose also prints the configured diagnostic log to the console.\n"
                      "ESP32-S3 transcription is sent to the focused editor. Select readback on the watch to enable TTS.\n"
                      "HTTP defaults to 127.0.0.1:8080. Set HMI_HTTP_TOKEN for remote connections.");
            return 0;
        }
        if (launch.history)
        {
            std::string error;
            if (!hmi::app::write_voice_archive(std::cout, hmi::base::process_directory(), &error))
                throw std::runtime_error(error);
            return 0;
        }
        if (launch.delete_speaker_profile || launch.delete_whisper_speaker_profile)
        {
            std::string error;
            const auto profile = launch.delete_whisper_speaker_profile
                ? hmi::engine::default_whisper_speaker_profile_path(&error)
                : hmi::engine::default_speaker_profile_path(&error);
            if (profile.empty() || !hmi::engine::remove_speaker_profile(profile, &error))
                throw std::runtime_error(error);
            std::puts(launch.delete_whisper_speaker_profile
                ? "[speaker profile] Local whisper speaker profile cleared. Subsequent recordings use the original audio until reenrollment."
                : "[speaker profile] Local speaker profile for current Windows user has been cleared.");
            return 0;
        }
        if (!SetConsoleCtrlHandler(console_signal, TRUE))
            throw std::runtime_error("cannot register console shutdown handler");
        auto settings = load_settings();
        if (launch.verbose)
            settings.logging.console = true;
        hmi::base::Logger logger;
        std::string error;
        if (!logger.configure(settings.logging, &error))
            std::fprintf(stderr, "voice logging: %s\n", error.c_str());
        else
        {
            const auto log_file = settings.logging.file.u8string();
            std::printf("[log] %s\n", reinterpret_cast<const char *>(log_file.c_str()));
            std::size_t config_length = 0;
            const bool config_override = _wgetenv_s(&config_length, nullptr, 0, L"HMI_CONFIG") == 0 && config_length > 1;
            const char *mode = launch.http ? "http" : (launch.ble || !settings.voice.audio_source.use_quic ? "ble" : "wifi_quic");
            logger.write(hmi::base::LogLevel::Info, "voice",
                         "event=voice_startup pid=" + std::to_string(GetCurrentProcessId()) +
                         " executable_sha256=" + executable_sha256() +
                         " config_source=" + (config_override ? "environment" : "executable_default") +
                         " mode=" + mode);
        }
        if (launch.http)
            return run_http(settings.voice, launch.server);
        settings.voice.speaker_mode = launch.speaker_mode;
        settings.voice.enroll_whisper_speaker = launch.enroll_whisper_speaker;
        settings.voice.replace_speaker_profile = launch.replace_speaker_profile;
        settings.voice.target_speaker.enabled = settings.voice.target_speaker.enabled || launch.target_speaker;
        settings.voice.echo_cancel = launch.echo_cancel;
        if (launch.ble)
            settings.voice.audio_source.use_quic = false;
        return run_board(settings.voice, logger);
    }
    catch (const std::exception &error)
    {
        std::fprintf(stderr, "voice: %s\n", error.what());
        return 1;
    }
}

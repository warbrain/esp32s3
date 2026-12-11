#include <winsock2.h>

#include "check.hpp"
#include "app/settings.hpp"
#include "base/config.hpp"
#include "base/logger.hpp"
#include "base/project_paths.hpp"

#include <windows.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace
{
class SettingsDirectory
{
public:
    SettingsDirectory()
    {
        parent_ = std::filesystem::absolute(std::filesystem::temp_directory_path()).lexically_normal();
        path = parent_ / (L"hmi-settings-中文-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
            std::to_wstring(std::chrono::steady_clock::now().time_since_epoch().count()));
        std::filesystem::create_directories(path);
    }
    ~SettingsDirectory()
    {
        std::error_code error;
        const auto resolved = std::filesystem::weakly_canonical(path, error);
        const auto base = std::filesystem::weakly_canonical(parent_, error);
        if (!error && resolved.parent_path() == base && resolved.filename().native().starts_with(L"hmi-settings-"))
            std::filesystem::remove_all(resolved, error);
    }

    std::filesystem::path path;

private:
    std::filesystem::path parent_;
};

class ScopedSettingsEnvironment
{
public:
    ScopedSettingsEnvironment(const wchar_t *name, const std::filesystem::path &value) : name_(name)
    {
        wchar_t *old = nullptr;
        std::size_t size = 0;
        if (_wdupenv_s(&old, &size, name) == 0 && old) previous_ = old;
        std::free(old);
        _wputenv_s(name_.c_str(), value.c_str());
    }
    ~ScopedSettingsEnvironment() { _wputenv_s(name_.c_str(), previous_.c_str()); }

private:
    std::wstring name_;
    std::wstring previous_;
};

class LoopbackUdpEndpoint
{
public:
    LoopbackUdpEndpoint()
    {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) return;
        initialized_ = true;
        socket_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (socket_ == INVALID_SOCKET) return;
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int size = sizeof(local);
        if (bind(socket_, reinterpret_cast<sockaddr *>(&local), sizeof(local)) == 0 &&
            getsockname(socket_, reinterpret_cast<sockaddr *>(&local), &size) == 0)
            port = ntohs(local.sin_port);
    }

    ~LoopbackUdpEndpoint()
    {
        if (socket_ != INVALID_SOCKET) closesocket(socket_);
        if (initialized_) WSACleanup();
    }

    LoopbackUdpEndpoint(const LoopbackUdpEndpoint &) = delete;
    LoopbackUdpEndpoint &operator=(const LoopbackUdpEndpoint &) = delete;

    int port = 0;

private:
    SOCKET socket_ = INVALID_SOCKET;
    bool initialized_ = false;
};

std::string utf8(const std::filesystem::path &path)
{
    const auto text = path.generic_u8string();
    return {reinterpret_cast<const char *>(text.data()), text.size()};
}

bool same_settings(const hmi::app::Settings &left, const hmi::app::Settings &right)
{
    const auto &left_mics = left.voice.audio_source.stereo_calibration;
    const auto &right_mics = right.voice.audio_source.stereo_calibration;
    for (std::size_t channel = 0; channel < left_mics.size(); ++channel)
        if (left_mics[channel].gain != right_mics[channel].gain ||
            left_mics[channel].delay_samples != right_mics[channel].delay_samples ||
            left_mics[channel].inverted != right_mics[channel].inverted)
            return false;
    return left.voice.backend == right.voice.backend && left.voice.threads == right.voice.threads &&
        left.voice.audio_source.use_quic == right.voice.audio_source.use_quic &&
        left.voice.audio_source.quic_pcm16_uplink == right.voice.audio_source.quic_pcm16_uplink &&
        left.voice.audio_source.quic_adaptive_opus_jitter == right.voice.audio_source.quic_adaptive_opus_jitter &&
        left.voice.audio_source.quic_playback_rate_hz == right.voice.audio_source.quic_playback_rate_hz &&
        left.voice.audio_source.ble_relay_port == right.voice.audio_source.ble_relay_port &&
        left.voice.audio_source.capture_direction_diagnostics == right.voice.audio_source.capture_direction_diagnostics &&
        left.voice.audio_source.directional_mix == right.voice.audio_source.directional_mix &&
        left.voice.tts_enabled == right.voice.tts_enabled &&
        left.voice.history_enabled == right.voice.history_enabled &&
        left.voice.save_capture_samples == right.voice.save_capture_samples &&
        left.voice.save_asr_samples == right.voice.save_asr_samples &&
        left.voice.audio_sample_directory == right.voice.audio_sample_directory &&
        left.voice.echo_shadow == right.voice.echo_shadow &&
        left.voice.target_speaker.enabled == right.voice.target_speaker.enabled &&
        left.voice.target_speaker.separator_model == right.voice.target_speaker.separator_model &&
        left.voice.target_speaker.min_score == right.voice.target_speaker.min_score &&
        left.voice.target_speaker.min_margin == right.voice.target_speaker.min_margin &&
        left.voice.tts_prewarm == right.voice.tts_prewarm && left.voice.asr_model == right.voice.asr_model &&
        left.voice.asr_lora == right.voice.asr_lora &&
        left.voice.assistant.provider == right.voice.assistant.provider &&
        left.voice.assistant.model == right.voice.assistant.model &&
        left.voice.assistant.port == right.voice.assistant.port &&
        left.voice.assistant.deepseek_model == right.voice.assistant.deepseek_model &&
        left.voice.assistant.local_server == right.voice.assistant.local_server &&
        left.voice.assistant.local_weights == right.voice.assistant.local_weights &&
        left.voice.assistant.local_gpu_layers == right.voice.assistant.local_gpu_layers &&
        left.voice.vad_enabled == right.voice.vad_enabled &&
        left.voice.vad_threshold == right.voice.vad_threshold && left.voice.vad_model == right.voice.vad_model &&
        left.voice.preview_interval_seconds == right.voice.preview_interval_seconds &&
        left.voice.refine == right.voice.refine && left.voice.maximum_audio_seconds == right.voice.maximum_audio_seconds &&
        left.voice.tts_model_family == right.voice.tts_model_family &&
        left.voice.tts_model == right.voice.tts_model &&
        left.voice.tts_voxcpm2_reference_wav == right.voice.tts_voxcpm2_reference_wav &&
        left.voice.tts_voxcpm2_style == right.voice.tts_voxcpm2_style &&
        left.voice.tts_gain_db == right.voice.tts_gain_db &&
        left.legacy_rules_file == right.legacy_rules_file &&
        left.logging.file == right.logging.file && left.logging.level == right.logging.level &&
        left.logging.max_bytes == right.logging.max_bytes && left.logging.max_files == right.logging.max_files &&
        left.logging.console == right.logging.console;
}

std::string read_text(const std::filesystem::path &file)
{
    std::ifstream input(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}
}

HMI_TEST(settings_defaults_and_empty_yaml_mapping)
{
    SettingsDirectory directory;
    hmi::base::Config config;
    auto settings = hmi::app::default_settings(directory.path);
    CHECK(settings.voice.backend == "auto");
    CHECK(settings.voice.threads == 4);
    CHECK(!settings.voice.tts_prewarm);
    CHECK(!settings.voice.tts_enabled);
    CHECK(settings.voice.tts_model_family == "qwen3_tts");
    CHECK(settings.voice.assistant.provider == hmi::app::AssistantProvider::Local);
    CHECK(settings.voice.assistant.model.empty());
    CHECK(settings.voice.assistant.deepseek_model == "deepseek-flash");
    CHECK(settings.voice.assistant.local_server.empty());
    CHECK(settings.voice.assistant.local_weights.empty());
    CHECK(settings.voice.assistant.local_gpu_layers == 24);
    CHECK(settings.voice.asr_lora.empty());
    CHECK(!settings.voice.target_speaker.enabled);
    CHECK(settings.voice.target_speaker.separator_model.empty());
    CHECK(!settings.voice.target_speaker.min_score && !settings.voice.target_speaker.min_margin);
    CHECK(settings.voice.vad_enabled);
    CHECK(settings.voice.vad_threshold == 0.35f);
    const auto project = hmi::base::project_root(directory.path);
    CHECK(settings.voice.vad_model == project / L"models/frontend/silero_vad_16k.safetensors");
    CHECK(settings.voice.preview_interval_seconds == 0.65);
    CHECK(settings.voice.refine && settings.voice.maximum_audio_seconds == 30);
    CHECK(settings.logging.file == directory.path / L"logs/hmi.log");
    CHECK(settings.logging.level == hmi::base::LogLevel::Info);
    std::string error = "old error";
    CHECK(hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(error.empty());
    CHECK(same_settings(settings, hmi::app::default_settings(directory.path)));
}

HMI_TEST(settings_omit_retired_options_and_tolerate_legacy_yaml)
{
    SettingsDirectory directory;
    const auto file = directory.path / L"config/app.yaml";
    auto settings = hmi::app::default_settings(directory.path);
    CHECK(settings.voice.audio_source.use_quic);
    std::string error;
    CHECK(hmi::app::write_default_settings(file, settings, directory.path, &error));
    hmi::base::Config config;
    CHECK(config.load(file, &error));
    CHECK(!config.value("hotkeys").IsDefined());
    CHECK(!config.value("audio.source").IsDefined());
    CHECK(!config.value("audio.esp32_host").IsDefined());
    CHECK(!config.value("audio.esp32_port").IsDefined());
    CHECK(!config.value("rules").IsDefined());
    CHECK(config.set("hotkeys", std::string("legacy")));
    CHECK(config.set("audio.source", "local"));
    CHECK(config.set("rules", "legacy"));
    CHECK(hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(settings.voice.audio_source.use_quic);
}

HMI_TEST(settings_migrate_legacy_board_transport_to_quic_or_local_ble)
{
    SettingsDirectory directory;
    hmi::base::Config config;
    hmi::app::Settings settings;
    std::string error;
    CHECK(config.set("audio.transport", "udp"));
    CHECK(config.set("audio.esp32_host", "192.0.2.10"));
    CHECK(config.set("audio.esp32_port", 6200));
    CHECK(config.set("audio.quic.port", 6443));
    CHECK(config.set("audio.quic.server_name", "voice.example"));
    CHECK(hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(settings.voice.audio_source.use_quic);
    CHECK(settings.voice.audio_source.quic_port == 6443);
    CHECK(settings.voice.audio_source.quic_server_name == "voice.example");
    CHECK(settings.voice.audio_source.ble_relay_port == 5000);

    CHECK(config.set("audio.esp32_host", "127.0.0.1"));
    CHECK(hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(!settings.voice.audio_source.use_quic);
    CHECK(settings.voice.audio_source.ble_relay_port == 6200);

    CHECK(config.set("audio.transport", "ble"));
    CHECK(config.set("audio.ble_relay_port", 6300));
    CHECK(hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(!settings.voice.audio_source.use_quic);
    CHECK(settings.voice.audio_source.ble_relay_port == 6300);

    const auto file = directory.path / L"config/app.yaml";
    CHECK(hmi::app::write_default_settings(file, settings, directory.path, &error));
    hmi::base::Config saved;
    CHECK(saved.load(file, &error));
    CHECK(saved.get<std::string>("audio.transport", "") == "ble");
    CHECK(saved.get<int>("audio.ble_relay_port", 0) == 6300);
    CHECK(saved.get<std::string>("audio.quic.server_name", "") == "voice.example");
    CHECK(!saved.value("audio.esp32_host").IsDefined());
    CHECK(!saved.value("audio.esp32_port").IsDefined());
}

HMI_TEST(settings_quic_uplink_format_defaults_and_round_trips)
{
    SettingsDirectory directory;
    hmi::base::Config config;
    hmi::app::Settings settings;
    std::string error;
    CHECK(hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(!settings.voice.audio_source.quic_pcm16_uplink);

    CHECK(config.set("audio.quic.uplink_format", "pcm16"));
    CHECK(config.set("audio.transport", "ble"));
    CHECK(hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(!settings.voice.audio_source.use_quic);
    CHECK(settings.voice.audio_source.quic_pcm16_uplink);

    const auto file = directory.path / L"config/app.yaml";
    CHECK(hmi::app::write_default_settings(file, settings, directory.path, &error));
    CHECK(config.load(file, &error));
    CHECK(config.get<std::string>("audio.quic.uplink_format", "") == "pcm16");
    CHECK(config.set("audio.transport", "quic"));
    CHECK(hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(settings.voice.audio_source.use_quic);
    CHECK(settings.voice.audio_source.quic_pcm16_uplink);

    CHECK(config.set("audio.quic.uplink_format", "opus"));
    CHECK(hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(!settings.voice.audio_source.quic_pcm16_uplink);
}

HMI_TEST(settings_audio_samples_default_off_and_save_independently)
{
    SettingsDirectory directory;
    hmi::base::Config config;
    hmi::app::Settings settings;
    std::string error;
    CHECK(hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(!settings.voice.save_capture_samples);
    CHECK(!settings.voice.save_asr_samples);
    CHECK(settings.voice.audio_sample_directory == directory.path / L"audio-samples");

    CHECK(config.set("audio.samples.recognition", true));
    CHECK(config.set("audio.samples.directory", "diagnostics/samples"));
    CHECK(hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(!settings.voice.save_capture_samples);
    CHECK(settings.voice.save_asr_samples);
    CHECK(settings.voice.audio_sample_directory == directory.path / L"diagnostics/samples");

    const auto file = directory.path / L"config/app.yaml";
    CHECK(hmi::app::write_default_settings(file, settings, directory.path, &error));
    CHECK(config.load(file, &error));
    CHECK(config.get<std::string>("audio.samples.directory", "") == "diagnostics/samples");
    CHECK(config.set("audio.samples.capture", true));
    CHECK(config.set("audio.samples.recognition", false));
    CHECK(hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(settings.voice.save_capture_samples);
    CHECK(!settings.voice.save_asr_samples);
    CHECK(config.set("audio.samples.directory", ""));
    CHECK(!hmi::app::read_settings(config, directory.path, settings, &error));
}

HMI_TEST(settings_quic_opus_jitter_defaults_adaptive_and_saves_fixed)
{
    SettingsDirectory directory;
    hmi::base::Config config;
    hmi::app::Settings settings;
    std::string error;
    CHECK(hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(settings.voice.audio_source.quic_adaptive_opus_jitter);
    CHECK(config.set("audio.quic.opus_jitter", "fixed"));
    CHECK(hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(!settings.voice.audio_source.quic_adaptive_opus_jitter);

    const auto file = directory.path / L"config/app.yaml";
    CHECK(hmi::app::write_default_settings(file, settings, directory.path, &error));
    CHECK(config.load(file, &error));
    CHECK(config.get<std::string>("audio.quic.opus_jitter", "") == "fixed");
    CHECK(config.set("audio.quic.opus_jitter", "unknown"));
    CHECK(!hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(!settings.voice.audio_source.quic_adaptive_opus_jitter);
}

HMI_TEST(settings_board_playback_preserves_defaults_and_migrates_legacy_gain)
{
    SettingsDirectory directory;
    hmi::base::Config config;
    hmi::app::Settings settings;
    CHECK(hmi::app::read_settings(config, directory.path, settings));
    CHECK(settings.voice.audio_source.quic_playback_rate_hz == 48000);
    CHECK(!settings.voice.tts_gain_db);

    CHECK(config.set("voice.tts_voxcpm2_gain_db", 10.5));
    CHECK(hmi::app::read_settings(config, directory.path, settings));
    CHECK(!settings.voice.tts_gain_db);

    CHECK(config.set("voice.tts_model_family", "voxcpm2"));
    CHECK(hmi::app::read_settings(config, directory.path, settings));
    CHECK(settings.voice.tts_gain_db == 10.5);

    CHECK(config.set("voice.tts_gain_db", 0.0));
    CHECK(hmi::app::read_settings(config, directory.path, settings));
    CHECK(settings.voice.tts_gain_db == 0.0);

    CHECK(config.set("voice.tts_model_family", "qwen3_tts"));
    CHECK(config.set("voice.tts_gain_db", -6.0));
    CHECK(config.set("audio.quic.playback_rate_hz", 16000));
    CHECK(hmi::app::read_settings(config, directory.path, settings));
    CHECK(settings.voice.tts_gain_db == -6.0);
    CHECK(settings.voice.audio_source.quic_playback_rate_hz == 16000);

    const auto file = directory.path / L"config/app.yaml";
    CHECK(hmi::app::write_default_settings(file, settings, directory.path));
    CHECK(config.load(file));
    CHECK(!config.value("voice.tts_voxcpm2_gain_db").IsDefined());
    hmi::app::Settings round_trip;
    CHECK(hmi::app::read_settings(config, directory.path, round_trip));
    CHECK(same_settings(settings, round_trip));
}

HMI_TEST(settings_validate_boundaries_and_leave_previous_options_on_failure)
{
    SettingsDirectory directory;
    auto previous = hmi::app::default_settings(directory.path);
    previous.voice.backend = "vulkan";
    previous.voice.threads = 7;
    previous.logging.level = hmi::base::LogLevel::Debug;
    previous.logging.file = directory.path / L"previous.log";
    const std::vector<std::pair<std::string, YAML::Node>> invalid{
        {"schema", YAML::Node(2)}, {"voice.backend", YAML::Node("invalid")},
        {"voice.threads", YAML::Node(0)}, {"voice.threads", YAML::Node(257)},
        {"voice.threads", YAML::Node("many")}, {"voice.tts_prewarm", YAML::Node("maybe")},
        {"voice.tts_enabled", YAML::Node("maybe")},
        {"voice.tts_model_family", YAML::Node("unknown")},
        {"voice.tts_voxcpm2_gain_db", YAML::Node(-1.0)}, {"voice.tts_voxcpm2_gain_db", YAML::Node(13.0)},
        {"voice.tts_gain_db", YAML::Node(-13.0)}, {"voice.tts_gain_db", YAML::Node(13.0)},
        {"voice.tts_gain_db", YAML::Node(".nan")}, {"voice.tts_gain_db", YAML::Node(".inf")},
        {"voice.vad_enabled", YAML::Node("maybe")},
        {"voice.echo_shadow", YAML::Node("maybe")},
        {"voice.target_speaker", YAML::Node("manual")},
        {"voice.target_speaker.mode", YAML::Node("auto")},
        {"voice.target_speaker.min_score", YAML::Node(1.1)},
        {"voice.target_speaker.min_score", YAML::Node(".nan")},
        {"voice.target_speaker.min_margin", YAML::Node(0.0)},
        {"voice.target_speaker.min_margin", YAML::Node(2.1)},
        {"audio.stereo_calibration.left.gain", YAML::Node(0.0)},
        {"audio.stereo_calibration.right.delay_samples", YAML::Node(9.0)},
        {"audio.transport", YAML::Node("invalid")},
        {"audio.quic.uplink_format", YAML::Node("pcm24")},
        {"audio.quic.uplink_format", YAML::Node("")},
        {"audio.quic.playback_rate_hz", YAML::Node(24000)}, {"audio.quic.playback_rate_hz", YAML::Node("48k")},
        {"audio.ble_relay_port", YAML::Node(0)},
        {"audio.ble_relay_port", YAML::Node(65536)},
        {"voice.assistant.provider", YAML::Node("auto")},
        {"voice.assistant.deepseek_model", YAML::Node("")},
        {"voice.assistant.deepseek_model", YAML::Node("invalid model name")},
        {"voice.assistant.local_server", YAML::Node("llama-server.exe")},
        {"voice.assistant.local_gpu_layers", YAML::Node(-1)},
        {"voice.assistant.local_gpu_layers", YAML::Node(101)},
        {"voice.vad_threshold", YAML::Node(0.0)}, {"voice.vad_threshold", YAML::Node(1.0)},
        {"voice.vad_threshold", YAML::Node(".nan")}, {"voice.vad_threshold", YAML::Node(".inf")},
        {"voice.preview_interval_seconds", YAML::Node(0.49)}, {"voice.preview_interval_seconds", YAML::Node(11.0)},
        {"voice.refine", YAML::Node("maybe")}, {"voice.maximum_audio_seconds", YAML::Node(0)},
        {"voice.maximum_audio_seconds", YAML::Node(61)},
        {"logging.level", YAML::Node("verbose-invalid")}, {"logging.file", YAML::Node("")},
        {"logging.max_size_mb", YAML::Node(0)}, {"logging.max_size_mb", YAML::Node(1025)},
        {"logging.max_files", YAML::Node(0)}, {"logging.max_files", YAML::Node(33)},
        {"voice.asr_model", YAML::Node(std::string("bad\0path", 8))},
        {"voice.asr_lora", YAML::Node(std::string("bad\0path", 8))},
        {"voice.vad_model", YAML::Node(std::string("bad\0path", 8))}
    };
    for (const auto &[key, value] : invalid)
    {
        hmi::base::Config config;
        CHECK(config.set_node(key, value));
        auto settings = previous;
        std::string error;
        CHECK(!hmi::app::read_settings(config, directory.path, settings, &error));
        CHECK(!error.empty());
        CHECK(same_settings(settings, previous));
    }
    for (const int threads : {1, 256})
    {
        hmi::base::Config config;
        CHECK(config.set("voice.threads", threads));
        CHECK(config.set("logging.max_size_mb", threads == 1 ? 1 : 1024));
        CHECK(config.set("logging.max_files", threads == 1 ? 1 : 32));
        auto settings = previous;
        CHECK(hmi::app::read_settings(config, directory.path, settings));
        CHECK(settings.voice.threads == threads);
        CHECK(settings.logging.max_bytes == static_cast<std::size_t>(threads == 1 ? 1 : 1024) * 1024 * 1024);
    }
}

HMI_TEST(settings_reject_malformed_sections_instead_of_silently_using_defaults)
{
    SettingsDirectory directory;
    for (const std::string_view section : {"voice", "audio", "logging"})
    {
        for (const auto &value : {YAML::Node(17), YAML::Node(YAML::NodeType::Sequence), YAML::Node(YAML::NodeType::Null)})
        {
            hmi::base::Config config;
            CHECK(config.set_node(section, value));
            auto settings = hmi::app::default_settings(directory.path);
            const auto previous = settings;
            std::string error;
            CHECK(!hmi::app::read_settings(config, directory.path, settings, &error));
            CHECK(!error.empty());
            CHECK(same_settings(settings, previous));
        }
    }
}

HMI_TEST(settings_resolve_unicode_paths_from_application_directory)
{
    SettingsDirectory directory;
    const auto base = directory.path / L"程序";
    hmi::base::Config config;
    CHECK(config.set("voice.backend", "cuda"));
    CHECK(config.set("voice.tts_prewarm", true));
    CHECK(config.set("voice.asr_model", utf8(L"../模型/识别.gguf")));
    CHECK(config.set("voice.asr_lora", utf8(L"../模型/适配器")));
    CHECK(config.set("voice.tts_model", utf8(L"模型/合成.gguf")));
    CHECK(config.set("voice.vad_model", utf8(L"模型/静音检测.safetensors")));
    CHECK(config.set("voice.assistant.model", "qwen"));
    CHECK(config.set("voice.assistant.local_server", utf8(L"模型服务/服务.exe")));
    CHECK(config.set("voice.assistant.local_weights", utf8(L"../模型/会话.gguf")));
    CHECK(config.set("voice.assistant.local_gpu_layers", 0));
    CHECK(config.set("rules.file", utf8(L"规则/语音.json")));
    CHECK(config.set("logging.file", utf8(L"日志/运行.log")));
    CHECK(config.set("logging.level", "warning"));
    hmi::app::Settings settings;
    CHECK(hmi::app::read_settings(config, base, settings));
    CHECK(settings.voice.tts_prewarm);
    CHECK(settings.voice.asr_model == (base / L"../模型/识别.gguf").lexically_normal());
    CHECK(settings.voice.asr_lora == (base / L"../模型/适配器").lexically_normal());
    CHECK(settings.voice.tts_model == base / L"模型/合成.gguf");
    CHECK(settings.voice.vad_model == base / L"模型/静音检测.safetensors");
    CHECK(settings.voice.assistant.local_server == base / L"模型服务/服务.exe");
    CHECK(settings.voice.assistant.local_weights == directory.path / L"模型/会话.gguf");
    CHECK(settings.voice.assistant.local_gpu_layers == 0);
    CHECK(settings.legacy_rules_file == base / L"规则/语音.json");
    CHECK(settings.logging.file == base / L"日志/运行.log");
    CHECK(settings.logging.level == hmi::base::LogLevel::Warning);
    const auto absolute = directory.path / L"绝对模型.gguf";
    CHECK(config.set("voice.asr_model", utf8(absolute)));
    CHECK(hmi::app::read_settings(config, base, settings));
    CHECK(settings.voice.asr_model == absolute);
    CHECK(config.set("voice.assistant.local_server", ""));
    CHECK(hmi::app::read_settings(config, base, settings));
    CHECK(hmi::app::assistant_uses_native_model(settings.voice.assistant));
    CHECK(settings.voice.assistant.local_weights == directory.path / L"模型/会话.gguf");
}

HMI_TEST(settings_default_file_and_custom_options_roundtrip)
{
    SettingsDirectory directory;
    const auto base = directory.path / L"应用";
    const auto file = base / L"config/应用.yaml";
    auto written = hmi::app::default_settings(base);
    std::string error;
    CHECK(hmi::app::write_default_settings(file, written, base, &error));
    hmi::base::Config config;
    CHECK(config.load(file, &error));
    hmi::app::Settings read;
    CHECK(hmi::app::read_settings(config, base, read, &error));
    CHECK(read.voice.backend == written.voice.backend);
    CHECK(read.voice.threads == written.voice.threads);
    CHECK(read.voice.history_enabled);
    CHECK(!read.voice.audio_source.capture_direction_diagnostics);
    CHECK(!read.voice.audio_source.directional_mix);
    CHECK(read.legacy_rules_file.empty());
    CHECK(read.logging.file == written.logging.file);
    CHECK(read.logging.max_bytes == written.logging.max_bytes);
    written.voice.backend = "cpu";
    written.voice.threads = 3;
    written.voice.tts_enabled = true;
    written.voice.tts_prewarm = false;
    written.voice.history_enabled = false;
    written.voice.preview_interval_seconds = 0.5;
    written.voice.refine = false;
    written.voice.maximum_audio_seconds = 60;
    written.voice.vad_enabled = false;
    written.voice.echo_shadow = true;
    written.voice.audio_source.stereo_calibration[1] = {0.875f, 1.5f, true};
    written.voice.audio_source.capture_direction_diagnostics = true;
    written.voice.audio_source.directional_mix = hmi::audio::DirectionalMixCalibration{1.5f, -0.5f, 0.60f};
    written.voice.vad_threshold = 0.6f;
    written.voice.vad_model = base / L"模型/静音检测.safetensors";
    written.voice.asr_model = base / L"模型/识别.gguf";
    written.voice.asr_lora = directory.path / L"模型/适配器";
    written.voice.target_speaker = {true, base / L"模型/分离.gguf", 0.6f, 0.15f};
    written.voice.assistant.provider = hmi::app::AssistantProvider::DeepSeek;
    written.voice.assistant.model = "qwen3";
    written.voice.assistant.deepseek_model = "deepseek-test";
    written.voice.assistant.port = 8081;
    written.voice.assistant.local_server = base / L"模型服务/服务.exe";
    written.voice.assistant.local_weights = base / L"模型/会话.gguf";
    written.voice.assistant.local_gpu_layers = 100;
    written.voice.tts_model_family = "voxcpm2";
    written.voice.tts_model = base / L"模型/合成.gguf";
    written.voice.tts_voxcpm2_reference_wav = base / L"模型/音色.wav";
    written.voice.tts_voxcpm2_style = "自然平静，语速适中";
    written.voice.tts_gain_db = 9.0;
    written.logging.file = base / L"日志/应用.log";
    written.logging.level = hmi::base::LogLevel::Warning;
    written.logging.max_bytes = 9 * 1024 * 1024;
    written.logging.max_files = 5;
    CHECK(hmi::app::write_default_settings(file, written, base, &error));
    CHECK(config.load(file, &error));
    CHECK(config.get<std::string>("voice.asr_lora", "") == utf8(L"../模型/适配器"));
    CHECK(config.get<std::string>("voice.target_speaker.separator_model", "") == utf8(L"模型/分离.gguf"));
    CHECK(config.get<std::string>("voice.vad_model", "") == utf8(L"模型/静音检测.safetensors"));
    CHECK(config.get<std::string>("voice.assistant.local_weights", "") == utf8(L"模型/会话.gguf"));
    CHECK(!config.value("audio.capture.wiener").IsDefined());
    CHECK(config.set("audio.capture.wiener", true));
    CHECK(hmi::app::read_settings(config, base, read, &error));
    CHECK(same_settings(read, written));
}

HMI_TEST(settings_directional_mix_requires_separate_calibrated_lags)
{
    SettingsDirectory directory;
    hmi::base::Config config;
    hmi::app::Settings settings;
    std::string error;
    CHECK(config.set("audio.capture.directional_mix.target_lag_samples_16k", 1.5f));
    CHECK(!hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(error.find("audio.capture.directional_mix") != std::string::npos);
    CHECK(config.set("audio.capture.directional_mix.interference_lag_samples_16k", 1.1f));
    CHECK(config.set("audio.capture.directional_mix.left_weight", 0.60f));
    CHECK(!hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(config.set("audio.capture.directional_mix.interference_lag_samples_16k", -0.5f));
    CHECK(config.set("audio.capture.directional_mix.left_weight", 0.75f));
    CHECK(!hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(config.set("audio.capture.directional_mix.left_weight", 0.60f));
    CHECK(hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(settings.voice.audio_source.directional_mix.has_value());
    CHECK(!settings.voice.audio_source.capture_direction_diagnostics);
}

HMI_TEST(settings_log_path_cannot_overwrite_configuration_rules_or_models)
{
    SettingsDirectory directory;
    const auto file = directory.path / L"config/app.yaml";
    auto settings = hmi::app::default_settings(directory.path);
    settings.legacy_rules_file = directory.path / L"rules/custom-legacy.json";
    std::string error;
    const bool valid_default = hmi::app::validate_settings_paths(settings, file, directory.path, &error);
    if (!valid_default) std::fprintf(stderr, "settings path validation: %s\n", error.c_str());
    CHECK(valid_default);
    for (const auto &input : {file, directory.path / L"rules/voice.json", settings.legacy_rules_file})
    {
        settings.logging.file = input;
        CHECK(!hmi::app::validate_settings_paths(settings, file, directory.path, &error));
        CHECK(error.find("logging.file") != std::string::npos);
    }
    settings.logging.file = directory.path / L"CONFIG/APP.YAML";
    CHECK(!hmi::app::validate_settings_paths(settings, file, directory.path, &error));
    settings.voice.asr_model = directory.path / L"models/asr.gguf";
    settings.logging.file = settings.voice.asr_model;
    CHECK(!hmi::app::validate_settings_paths(settings, file, directory.path, &error));
    settings.logging.file = settings.voice.vad_model;
    CHECK(!hmi::app::validate_settings_paths(settings, file, directory.path, &error));
    settings.voice.target_speaker.separator_model = directory.path / L"models/tf-gridnet.gguf";
    settings.logging.file = settings.voice.target_speaker.separator_model;
    CHECK(!hmi::app::validate_settings_paths(settings, file, directory.path, &error));
    CHECK(error.find("logging.file") != std::string::npos);
    settings.voice.assistant.local_server = directory.path / L"tools/llama-server.exe";
    settings.voice.assistant.local_weights = directory.path / L"models/assistant.gguf";
    for (const auto &input : {settings.voice.assistant.local_server, settings.voice.assistant.local_weights})
    {
        settings.logging.file = input;
        CHECK(!hmi::app::validate_settings_paths(settings, file, directory.path, &error));
        CHECK(error.find("logging.file") != std::string::npos);
    }
    settings.logging.file = directory.path / L"alias.log";
    std::filesystem::create_directories(file.parent_path());
    { std::ofstream output(file, std::ios::binary); output << "schema: 1\n"; }
    std::error_code link_error;
    std::filesystem::create_hard_link(file, settings.logging.file, link_error);
    if (link_error)
    {
        std::fprintf(stderr, "settings log hard-link fixture: %s\n", link_error.message().c_str());
        CHECK(!link_error);
        return;
    }
    CHECK(!hmi::app::validate_settings_paths(settings, file, directory.path, &error));
    CHECK(read_text(file) == "schema: 1\n");
}

HMI_TEST(settings_managed_local_assistant_requires_alias_and_keeps_paths_in_project)
{
    SettingsDirectory directory;
    const auto file = directory.path / L"config/app.yaml";
    hmi::base::Config config;
    CHECK(config.set("voice.assistant.local_server", "tools/llama-server.exe"));
    CHECK(config.set("voice.assistant.local_weights", "models/assistant.gguf"));
    auto settings = hmi::app::default_settings(directory.path);
    const auto previous = settings;
    std::string error;
    CHECK(!hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(error.find("voice.assistant.model") != std::string::npos);
    CHECK(same_settings(settings, previous));

    CHECK(config.set("voice.assistant.model", "qwen"));
    CHECK(hmi::app::read_settings(config, directory.path, settings, &error));
    CHECK(hmi::app::validate_settings_paths(settings, file, directory.path, &error));

    const auto outside = hmi::base::project_root(directory.path).parent_path();
    auto invalid = settings;
    invalid.voice.assistant.local_server = outside / L"llama-server.exe";
    CHECK(!hmi::app::validate_settings_paths(invalid, file, directory.path, &error));
    invalid = settings;
    invalid.voice.assistant.local_weights = outside / L"assistant.gguf";
    CHECK(!hmi::app::validate_settings_paths(invalid, file, directory.path, &error));
}

HMI_TEST(settings_asr_lora_paths_protect_the_checkpoint_and_metadata)
{
    SettingsDirectory directory;
    const auto file = directory.path / L"config/app.yaml";
    const auto adapter = directory.path / L"models/适配器";
    const auto checkpoint = adapter / L"adapter_model.safetensors";
    const auto metadata = adapter / L"adapter_config.json";
    std::filesystem::create_directories(adapter);
    { std::ofstream output(checkpoint, std::ios::binary); output << "checkpoint"; }
    { std::ofstream output(metadata, std::ios::binary); output << "{}"; }
    auto settings = hmi::app::default_settings(directory.path);
    const auto good_log = settings.logging.file;
    std::string error;
    settings.voice.asr_lora = hmi::base::project_root(directory.path).parent_path() / L"outside-adapter";
    CHECK(!hmi::app::validate_settings_paths(settings, file, directory.path, &error));

    settings.voice.asr_lora = adapter;
    CHECK(hmi::app::validate_settings_paths(settings, file, directory.path, &error));
    settings.logging.file = adapter / L"subdirectory/output.log";
    CHECK(!hmi::app::validate_settings_paths(settings, file, directory.path, &error));
    settings.voice.asr_lora = checkpoint;
    settings.logging.file = checkpoint;
    CHECK(!hmi::app::validate_settings_paths(settings, file, directory.path, &error));
    settings.logging.file = metadata;
    CHECK(!hmi::app::validate_settings_paths(settings, file, directory.path, &error));
    settings.logging.file = good_log;
    CHECK(hmi::app::validate_settings_paths(settings, file, directory.path, &error));
}

HMI_TEST(settings_frontend_paths_stay_in_project_and_accept_custom_overrides)
{
    SettingsDirectory directory;
    const auto file = directory.path / L"config/app.yaml";
    auto settings = hmi::app::default_settings(directory.path);
    std::string error;
    const auto project = hmi::base::project_root(directory.path);
    const auto outside = project.parent_path();
    CHECK(outside != project);
    CHECK(hmi::app::validate_settings_paths(settings, file, directory.path, &error));
    auto invalid = settings;
    invalid.voice.vad_model = outside / L"outside-vad.safetensors";
    CHECK(!hmi::app::validate_settings_paths(invalid, file, directory.path, &error));
    CHECK(!error.empty());
    CHECK(hmi::app::write_default_settings(file, settings, directory.path, &error));
    hmi::base::Config changed;
    CHECK(changed.load(file, &error));
    CHECK(changed.set("voice.vad_enabled", false));
    CHECK(changed.set("voice.vad_model", "models/frontend/custom-vad.safetensors"));
    CHECK(changed.set("voice.denoise_enabled", true));
    CHECK(changed.set("voice.hgtcrn_enabled", false));
    CHECK(changed.set("voice.hgtcrn_model", "models/frontend/custom-dual.safetensors"));
    CHECK(changed.set("voice.denoise_model", "models/frontend/custom.safetensors"));
    CHECK(changed.set("voice.vad_threshold", 0.6));
    CHECK(changed.set("voice.frontend_note", "保留"));
    CHECK(changed.save(file, &error));
    CHECK(changed.load(file, &error));
    CHECK(hmi::app::read_settings(changed, directory.path, settings, &error));
    CHECK(!settings.voice.vad_enabled);
    CHECK(settings.voice.vad_model == directory.path / L"models/frontend/custom-vad.safetensors");
    CHECK(settings.voice.vad_threshold == 0.6f);
    CHECK(changed.get<std::string>("voice.frontend_note", "") == "保留");
}

HMI_TEST(settings_configured_logger_records_async_voice_sdk_startup_failure)
{
    SettingsDirectory directory;
    const auto missing = directory.path / L"missing-settings-sdk.dll";
    ScopedSettingsEnvironment sdk(L"HMI_NATIVE_DLL", missing);
    const LoopbackUdpEndpoint board;
    CHECK(board.port != 0);
    if (board.port == 0) return;
    hmi::base::Logger logger;
    hmi::base::LoggerOptions logging;
    logging.file = directory.path / L"日志/语音错误.log";
    logging.level = hmi::base::LogLevel::Error;
    std::string error;
    CHECK(logger.configure(logging, &error));
    hmi::app::VoiceRuntime runtime(&logger);
    hmi::app::VoiceOptions options;
    options.audio_source.use_quic = false;
    options.audio_source.ble_relay_port = board.port;
    options.tts_prewarm = false;
    CHECK(runtime.start(options, &error));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    hmi::app::VoiceSnapshot snapshot;
    do
    {
        snapshot = runtime.snapshot();
        if (snapshot.state == hmi::app::VoiceState::Unavailable) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    } while (std::chrono::steady_clock::now() < deadline);
    runtime.stop();
    logger.flush();
    CHECK(snapshot.state == hmi::app::VoiceState::Unavailable);
    CHECK(!snapshot.engine_ready && !snapshot.model_ready);
    CHECK(snapshot.status.find("missing-settings-sdk.dll") != std::string::npos);
    const auto log = read_text(logging.file);
    CHECK(log.find("[error]") != std::string::npos);
    CHECK(log.find("[voice]") != std::string::npos);
    CHECK(log.find("missing-settings-sdk.dll") != std::string::npos);
    logger.shutdown();
}

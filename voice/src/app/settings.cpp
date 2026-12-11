#include "app/settings.hpp"
#include "app/voice_archive.hpp"
#include "base/config.hpp"
#include "base/project_paths.hpp"
#include "engine/audio_duration.hpp"
#include "net/esp32_audio.hpp"

#include <windows.h>

#include <cstdint>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <memory>
#include <stdexcept>

namespace hmi::app
{
namespace
{
std::string utf8(const std::filesystem::path &path)
{
    const auto value = path.generic_u8string();
    return {reinterpret_cast<const char *>(value.data()), value.size()};
}

std::filesystem::path native_path(const std::string &text, const std::filesystem::path &base_directory)
{
    if (text.find('\0') != std::string::npos) throw std::runtime_error("configuration path contains NUL");
    const std::filesystem::path path(std::u8string(reinterpret_cast<const char8_t *>(text.data()), text.size()));
    return path.is_absolute() ? path.lexically_normal() : (base_directory / path).lexically_normal();
}

std::filesystem::path comparable_path(const std::filesystem::path &path)
{
    std::error_code code;
    auto resolved = std::filesystem::weakly_canonical(path, code);
    // A first launch may not have the log/config parent directories yet.
    return code ? std::filesystem::absolute(path).lexically_normal() : resolved;
}

bool same_path_name(const std::filesystem::path &left, const std::filesystem::path &right)
{
    return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool same_file(const std::filesystem::path &left, const std::filesystem::path &right)
{
    std::error_code code;
    return same_path_name(left, right) || std::filesystem::equivalent(left, right, code);
}

bool inside_directory(const std::filesystem::path &path, const std::filesystem::path &directory)
{
    auto part = path.begin();
    for (const auto &directory_part : directory)
    {
        if (part == path.end() || !same_path_name(*part, directory_part)) return false;
        ++part;
    }
    return true;
}

template<class T>
bool read(const base::Config &config, const char *key, T &value)
{
    if (!config.value(key).IsDefined()) return false;
    std::string detail;
    if (!config.try_get(key, value, &detail)) throw std::runtime_error(std::string(key) + ": " + detail);
    return true;
}

std::optional<float> read_target_threshold(const base::Config &config, const char *key, float minimum, float maximum)
{
    float value = 0.0f;
    if (!read(config, key, value)) return std::nullopt;
    if (!std::isfinite(value) || value < minimum || value > maximum)
        throw std::runtime_error(std::string(key) + " is outside the supported cosine similarity range");
    return value;
}
}

std::filesystem::path executable_directory()
{
    wchar_t path[32768]{};
    const DWORD count = GetModuleFileNameW(nullptr, path, 32768);
    if (!count || count == 32768) throw std::runtime_error("cannot locate application directory");
    return std::filesystem::path(std::wstring(path, count)).parent_path();
}

std::filesystem::path settings_path()
{
    wchar_t *value = nullptr;
    std::size_t size = 0;
    _wdupenv_s(&value, &size, L"HMI_CONFIG");
    const std::unique_ptr<wchar_t, decltype(&std::free)> owner(value, &std::free);
    return value && *value ? std::filesystem::path(value) : executable_directory() / L"config/app.yaml";
}

Settings default_settings(const std::filesystem::path &base_directory)
{
    Settings settings;
    settings.voice.tts_prewarm = false;
    settings.voice.vad_model = base::project_root(base_directory) / L"models/frontend/silero_vad_16k.safetensors";
    settings.voice.audio_sample_directory = base_directory / L"audio-samples";
    settings.logging.file = base_directory / L"logs/hmi.log";
    return settings;
}

bool validate_settings_paths(const Settings &settings, const std::filesystem::path &configuration_file,
                             const std::filesystem::path &base_directory, std::string *error)
{
    try
    {
        const auto &assistant = settings.voice.assistant;
        std::filesystem::path local;
        for (const auto &input : {configuration_file, settings.logging.file, settings.legacy_rules_file,
                                  settings.voice.asr_model, settings.voice.tts_model, settings.voice.tts_voxcpm2_reference_wav,
                                  settings.voice.vad_model, settings.voice.target_speaker.separator_model,
                                  assistant.local_server, assistant.local_weights})
        {
            if (!input.empty() && !base::resolve_project_path(input, base_directory, local, error)) return false;
        }
        const auto log = comparable_path(settings.logging.file);
        const auto history = comparable_path(base_directory / voice_archive_relative_path);
        if (same_file(log, history)) throw std::runtime_error("logging.file must differ from local voice history");
        for (const auto &input : {configuration_file, base_directory / L"rules/voice.json", settings.legacy_rules_file,
                                  settings.voice.asr_model, settings.voice.tts_model,
                                  settings.voice.tts_voxcpm2_reference_wav,
                                  settings.voice.vad_model, settings.voice.target_speaker.separator_model,
                                  assistant.local_server, assistant.local_weights})
        {
            if (input.empty()) continue;
            const auto source = comparable_path(input);
            if (same_file(log, source))
                throw std::runtime_error("logging.file must differ from configuration, rules, models, and the local assistant server");
            if (settings.voice.history_enabled && same_file(history, source))
                throw std::runtime_error("local voice history must differ from configuration, rules, models, and the local assistant server");
        }
        if (!settings.voice.asr_lora.empty())
        {
            std::filesystem::path adapter;
            if (!base::resolve_project_path(settings.voice.asr_lora, base_directory, adapter, error)) return false;
            std::error_code code;
            const bool directory = std::filesystem::is_directory(adapter, code);
            const auto parent = directory ? adapter : adapter.parent_path();
            const auto verify_file = [&](const std::filesystem::path &file) {
                std::filesystem::path resolved;
                if (!base::resolve_project_path(file, base_directory, resolved, error)) return false;
                if (same_file(log, resolved))
                    throw std::runtime_error("logging.file must differ from the ASR adapter and its metadata");
                return true;
            };
            if (same_file(log, adapter) || (directory && inside_directory(log, adapter)))
                throw std::runtime_error("logging.file must stay separate from the ASR adapter");
            if (!verify_file(parent / L"adapter_config.json")) return false;
            if (directory)
            {
                // Match the SDK's checkpoint names, including aliases outside the adapter directory.
                for (const auto *name : {L"adapter_model.safetensors", L"adapter_model.pt", L"adapter_model.pth",
                                         L"adapter_model.bin", L"adapter_model.ckpt", L"adapter_model.gguf"})
                    if (!verify_file(parent / name)) return false;
            }
        }
        if (error) error->clear();
        return true;
    }
    catch (const std::exception &exception)
    {
        if (error) *error = exception.what();
        return false;
    }
}

bool read_settings(const base::Config &config, const std::filesystem::path &base_directory,
                   Settings &out, std::string *error)
{
    try
    {
        Settings parsed = default_settings(base_directory);
        int schema = 1;
        read(config, "schema", schema);
        if (schema != 1) throw std::runtime_error("unsupported application configuration schema");
        for (const char *section : {"voice", "audio", "logging"})
        {
            const auto node = config.value(section);
            if (node.IsDefined() && !node.IsMap()) throw std::runtime_error(std::string(section) + " must be a mapping");
        }
        read(config, "voice.backend", parsed.voice.backend);
        if (parsed.voice.backend != "auto" && parsed.voice.backend != "cpu" &&
            parsed.voice.backend != "cuda" && parsed.voice.backend != "vulkan")
            throw std::runtime_error("voice.backend must be auto, cpu, cuda, or vulkan");
        read(config, "voice.threads", parsed.voice.threads);
        if (parsed.voice.threads < 1 || parsed.voice.threads > 256)
            throw std::runtime_error("voice.threads must be 1..256");
        read(config, "voice.tts_enabled", parsed.voice.tts_enabled);
        read(config, "voice.tts_prewarm", parsed.voice.tts_prewarm);
        const auto history_section = config.value("voice.history");
        if (history_section.IsDefined() && !history_section.IsMap())
            throw std::runtime_error("voice.history must be a mapping");
        read(config, "voice.history.enabled", parsed.voice.history_enabled);
        read(config, "voice.vad_enabled", parsed.voice.vad_enabled);
        read(config, "voice.echo_shadow", parsed.voice.echo_shadow);
        const auto target_speaker_section = config.value("voice.target_speaker");
        if (target_speaker_section.IsDefined() && !target_speaker_section.IsMap())
            throw std::runtime_error("voice.target_speaker must be a mapping");
        auto &target_speaker = parsed.voice.target_speaker;
        std::string target_mode = "off", separator_model;
        read(config, "voice.target_speaker.mode", target_mode);
        if (target_mode != "off" && target_mode != "manual")
            throw std::runtime_error("voice.target_speaker.mode must be off or manual");
        target_speaker.enabled = target_mode == "manual";
        read(config, "voice.target_speaker.separator_model", separator_model);
        if (!separator_model.empty()) target_speaker.separator_model = native_path(separator_model, base_directory);
        target_speaker.min_score = read_target_threshold(config, "voice.target_speaker.min_score", -1.0f, 1.0f);
        target_speaker.min_margin = read_target_threshold(config, "voice.target_speaker.min_margin", 0.0f, 2.0f);
        if (target_speaker.min_margin == 0.0f)
            throw std::runtime_error("voice.target_speaker.min_margin must be positive");
        const auto assistant_section = config.value("voice.assistant");
        if (assistant_section.IsDefined() && !assistant_section.IsMap())
            throw std::runtime_error("voice.assistant must be a mapping");
        auto &assistant = parsed.voice.assistant;
        std::string provider = assistant.provider == AssistantProvider::DeepSeek ? "deepseek" : "local";
        read(config, "voice.assistant.provider", provider);
        if (provider != "local" && provider != "deepseek")
            throw std::runtime_error("voice.assistant.provider must be local or deepseek");
        assistant.provider = provider == "deepseek" ? AssistantProvider::DeepSeek : AssistantProvider::Local;
        read(config, "voice.assistant.port", assistant.port);
        read(config, "voice.assistant.model", assistant.model);
        read(config, "voice.assistant.deepseek_model", assistant.deepseek_model);
        read(config, "voice.assistant.local_gpu_layers", assistant.local_gpu_layers);
        if (assistant.local_gpu_layers < 0 || assistant.local_gpu_layers > 100)
            throw std::runtime_error("voice.assistant.local_gpu_layers must be 0..100");
        std::string server, weights;
        read(config, "voice.assistant.local_server", server);
        read(config, "voice.assistant.local_weights", weights);
        if (!server.empty() && weights.empty())
            throw std::runtime_error("voice.assistant.local_weights is required when local_server is set");
        if (!server.empty())
        {
            if (assistant.provider == AssistantProvider::Local && assistant.model.empty())
                throw std::runtime_error("voice.assistant.model must contain the managed local model alias");
            assistant.local_server = native_path(server, base_directory);
        }
        if (!weights.empty()) assistant.local_weights = native_path(weights, base_directory);
        if (!valid_assistant_options(assistant))
            throw std::runtime_error("voice.assistant requires port 1..65535 and valid model names of at most 128 bytes");
        read(config, "voice.vad_threshold", parsed.voice.vad_threshold);
        if (!std::isfinite(parsed.voice.vad_threshold) || parsed.voice.vad_threshold <= 0.0f || parsed.voice.vad_threshold >= 1.0f)
            throw std::runtime_error("voice.vad_threshold must be greater than zero and less than one");
        read(config, "voice.preview_interval_seconds", parsed.voice.preview_interval_seconds);
        if (!std::isfinite(parsed.voice.preview_interval_seconds) || parsed.voice.preview_interval_seconds < 0.5 ||
            parsed.voice.preview_interval_seconds > 10.0)
            throw std::runtime_error("voice.preview_interval_seconds must be 0.5..10 seconds");
        read(config, "voice.refine", parsed.voice.refine);
        read(config, "voice.maximum_audio_seconds", parsed.voice.maximum_audio_seconds);
        if (parsed.voice.maximum_audio_seconds < 1 || parsed.voice.maximum_audio_seconds > engine::kMaximumAudioSeconds)
            throw std::runtime_error("voice.maximum_audio_seconds must be 1.." + std::to_string(engine::kMaximumAudioSeconds));
        auto &audio = parsed.voice.audio_source;
        read(config, "audio.capture.direction_diagnostics", audio.capture_direction_diagnostics);
        if (config.value("audio.capture.directional_mix").IsDefined())
        {
            hmi::audio::DirectionalMixCalibration calibration{};
            if (!read(config, "audio.capture.directional_mix.target_lag_samples_16k", calibration.target_lag_samples) ||
                !read(config, "audio.capture.directional_mix.interference_lag_samples_16k", calibration.interference_lag_samples) ||
                !read(config, "audio.capture.directional_mix.left_weight", calibration.left_weight))
                throw std::runtime_error("audio.capture.directional_mix requires target_lag_samples_16k, "
                                         "interference_lag_samples_16k and left_weight");
            if (!hmi::audio::valid_directional_mix_calibration(calibration))
                throw std::runtime_error("audio.capture.directional_mix requires lags in [-3, 3] at 16 kHz "
                                         "at least 0.5 samples apart, and left_weight in [0.40, 0.60]");
            audio.directional_mix = calibration;
        }
        read(config, "audio.samples.capture", parsed.voice.save_capture_samples);
        read(config, "audio.samples.recognition", parsed.voice.save_asr_samples);
        std::string sample_directory;
        if (read(config, "audio.samples.directory", sample_directory))
        {
            if (sample_directory.empty()) throw std::runtime_error("audio.samples.directory must not be empty");
            parsed.voice.audio_sample_directory = native_path(sample_directory, base_directory);
        }
        constexpr const char *stereo_sides[] = {"left", "right"};
        for (std::size_t channel = 0; channel < audio.stereo_calibration.size(); ++channel)
        {
            const auto key = std::string("audio.stereo_calibration.") + stereo_sides[channel];
            auto &mic = audio.stereo_calibration[channel];
            read(config, (key + ".gain").c_str(), mic.gain);
            read(config, (key + ".delay_samples").c_str(), mic.delay_samples);
            read(config, (key + ".inverted").c_str(), mic.inverted);
            if (!hmi::audio::valid_microphone_calibration(mic))
                throw std::runtime_error(key + " gain must be 0.25..4 and delay_samples must be 0..8 at 16 kHz");
        }
        std::string transport = "quic";
        if (!read(config, "audio.transport", transport) || transport == "udp")
        {
            // Retired LAN endpoints use QUIC. Preserve older explicit local relay configurations.
            const auto legacy_endpoint = config.value("audio.esp32_host");
            if (legacy_endpoint.IsScalar() && legacy_endpoint.Scalar() == net::kBleRelayHost)
            {
                transport = "ble";
                if (!config.value("audio.ble_relay_port").IsDefined())
                    read(config, "audio.esp32_port", audio.ble_relay_port);
            }
            else
                transport = "quic";
        }
        if (transport != "quic" && transport != "ble")
            throw std::runtime_error("audio.transport must be \"quic\" or \"ble\"");
        audio.use_quic = transport == "quic";
        read(config, "audio.ble_relay_port", audio.ble_relay_port);
        if (audio.ble_relay_port < 1 || audio.ble_relay_port > 65535)
            throw std::runtime_error("audio.ble_relay_port must be 1..65535");
        read(config, "audio.quic.bind", audio.quic_bind);
        read(config, "audio.quic.mdns_host", audio.quic_mdns_host);
        read(config, "audio.quic.server_name", audio.quic_server_name);
        read(config, "audio.quic.port", audio.quic_port);
        read(config, "audio.quic.certificate_thumbprint", audio.quic_certificate);
        read(config, "audio.quic.device_key", audio.quic_device_key);
        std::string quic_uplink_format = "opus";
        read(config, "audio.quic.uplink_format", quic_uplink_format);
        if (quic_uplink_format != "opus" && quic_uplink_format != "pcm16")
            throw std::runtime_error("audio.quic.uplink_format must be \"opus\" or \"pcm16\"");
        audio.quic_pcm16_uplink = quic_uplink_format == "pcm16";
        std::string opus_jitter = "adaptive";
        read(config, "audio.quic.opus_jitter", opus_jitter);
        if (opus_jitter != "adaptive" && opus_jitter != "fixed")
            throw std::runtime_error("audio.quic.opus_jitter must be \"adaptive\" or \"fixed\"");
        audio.quic_adaptive_opus_jitter = opus_jitter == "adaptive";
        read(config, "audio.quic.playback_rate_hz", audio.quic_playback_rate_hz);
        if (audio.quic_playback_rate_hz != 16000 && audio.quic_playback_rate_hz != 48000)
            throw std::runtime_error("audio.quic.playback_rate_hz must be 16000 or 48000");
        const bool valid_mdns_host = !audio.quic_mdns_host.empty() && audio.quic_mdns_host.size() <= 63 &&
            std::all_of(audio.quic_mdns_host.begin(), audio.quic_mdns_host.end(), [](char ch) {
                return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                    (ch >= '0' && ch <= '9') || ch == '-';
            }) && audio.quic_mdns_host.front() != '-' && audio.quic_mdns_host.back() != '-';
        if (audio.quic_bind.empty() || audio.quic_bind.size() > 64 || !valid_mdns_host ||
            audio.quic_server_name.size() > 254 ||
            audio.quic_port < 1 || audio.quic_port > 65535 ||
            audio.quic_certificate.size() > 64 || audio.quic_device_key.size() > 64 ||
            (!audio.quic_device_key.empty() &&
             (audio.quic_device_key.size() != 64 ||
              !std::all_of(audio.quic_device_key.begin(), audio.quic_device_key.end(), [](char ch) {
                  return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
              }))))
            throw std::runtime_error("invalid audio.quic configuration");
        read(config, "audio.volume", parsed.voice.audio_source.volume);
        if (parsed.voice.audio_source.volume < 0 || parsed.voice.audio_source.volume > 100)
            throw std::runtime_error("audio.volume must be 0..100");
        std::string asr, asr_lora, tts, tts_reference, vad;
        read(config, "voice.asr_model", asr);
        read(config, "voice.asr_lora", asr_lora);
        read(config, "voice.tts_model_family", parsed.voice.tts_model_family);
        if (parsed.voice.tts_model_family != "qwen3_tts" && parsed.voice.tts_model_family != "voxcpm2")
            throw std::runtime_error("voice.tts_model_family must be qwen3_tts or voxcpm2");
        read(config, "voice.tts_model", tts);
        read(config, "voice.tts_voxcpm2_reference_wav", tts_reference);
        read(config, "voice.tts_voxcpm2_style", parsed.voice.tts_voxcpm2_style);
        if (double gain_db = 0.0; read(config, "voice.tts_gain_db", gain_db))
        {
            if (!std::isfinite(gain_db) || gain_db < net::Esp32Audio::min_stream_gain_db ||
                gain_db > net::Esp32Audio::max_stream_gain_db)
                throw std::runtime_error("voice.tts_gain_db must be between -12 and 12 dB");
            parsed.voice.tts_gain_db = gain_db;
        }
        else if (read(config, "voice.tts_voxcpm2_gain_db", gain_db))
        {
            if (!std::isfinite(gain_db) || gain_db < 0.0 || gain_db > net::Esp32Audio::max_stream_gain_db)
                throw std::runtime_error("voice.tts_voxcpm2_gain_db must be between 0 and 12 dB");
            if (parsed.voice.tts_model_family == "voxcpm2") parsed.voice.tts_gain_db = gain_db;
        }
        read(config, "voice.vad_model", vad);
        if (!asr.empty()) parsed.voice.asr_model = native_path(asr, base_directory);
        if (!asr_lora.empty()) parsed.voice.asr_lora = native_path(asr_lora, base_directory);
        if (!tts.empty()) parsed.voice.tts_model = native_path(tts, base_directory);
        if (!tts_reference.empty()) parsed.voice.tts_voxcpm2_reference_wav = native_path(tts_reference, base_directory);
        if (!vad.empty()) parsed.voice.vad_model = native_path(vad, base_directory);
        const auto legacy_rules = config.value("rules.file");
        if (legacy_rules.IsScalar() && !legacy_rules.Scalar().empty())
            parsed.legacy_rules_file = native_path(legacy_rules.Scalar(), base_directory);
        std::string level = "info", file = "logs/hmi.log";
        std::int64_t megabytes = 5;
        int files = 3;
        read(config, "logging.level", level);
        read(config, "logging.file", file);
        read(config, "logging.max_size_mb", megabytes);
        read(config, "logging.max_files", files);
        read(config, "logging.console", parsed.logging.console);
        if (!base::parse_log_level(level, parsed.logging.level)) throw std::runtime_error("invalid logging.level");
        if (file.empty()) throw std::runtime_error("logging.file must not be empty");
        if (megabytes < 1 || megabytes > 1024) throw std::runtime_error("logging.max_size_mb must be 1..1024");
        if (files < 1 || files > 32) throw std::runtime_error("logging.max_files must be 1..32");
        parsed.logging.file = native_path(file, base_directory);
        parsed.logging.max_bytes = static_cast<std::size_t>(megabytes) * 1024 * 1024;
        parsed.logging.max_files = static_cast<std::size_t>(files);
        out = std::move(parsed);
        if (error) error->clear();
        return true;
    }
    catch (const std::exception &failure)
    {
        if (error) *error = failure.what();
        return false;
    }
}

bool write_default_settings(const std::filesystem::path &file, const Settings &settings,
                            const std::filesystem::path &base_directory, std::string *error)
{
    base::Config config;
    const auto set = [&config, error](const char *key, const auto &value) { return config.set(key, value, error); };
    const auto path_text = [&base_directory](const std::filesystem::path &path) {
        const auto relative = path.is_absolute() ? path.lexically_relative(base_directory) : path;
        return utf8(relative.empty() ? path : relative);
    };
    const auto &assistant = settings.voice.assistant;
    const auto &target_speaker = settings.voice.target_speaker;
    if (const auto &mix = settings.voice.audio_source.directional_mix; mix &&
        (!set("audio.capture.directional_mix.target_lag_samples_16k", mix->target_lag_samples) ||
         !set("audio.capture.directional_mix.interference_lag_samples_16k", mix->interference_lag_samples) ||
         !set("audio.capture.directional_mix.left_weight", mix->left_weight))) return false;
    if (!set("schema", 1) || !set("voice.backend", settings.voice.backend) ||
        !set("voice.threads", settings.voice.threads) || !set("voice.tts_enabled", settings.voice.tts_enabled) ||
        !set("voice.tts_prewarm", settings.voice.tts_prewarm) ||
        !set("voice.history.enabled", settings.voice.history_enabled) ||
        !set("voice.echo_shadow", settings.voice.echo_shadow) ||
        !set("voice.target_speaker.mode", std::string(target_speaker.enabled ? "manual" : "off")) ||
        !set("voice.target_speaker.separator_model", path_text(target_speaker.separator_model)) ||
        (target_speaker.min_score && !set("voice.target_speaker.min_score", *target_speaker.min_score)) ||
        (target_speaker.min_margin && !set("voice.target_speaker.min_margin", *target_speaker.min_margin)) ||
        !set("audio.capture.direction_diagnostics", settings.voice.audio_source.capture_direction_diagnostics) ||
        !set("audio.samples.capture", settings.voice.save_capture_samples) ||
        !set("audio.samples.recognition", settings.voice.save_asr_samples) ||
        !set("audio.samples.directory", path_text(settings.voice.audio_sample_directory.empty()
            ? base_directory / L"audio-samples" : settings.voice.audio_sample_directory)) ||
        !set("audio.stereo_calibration.left.gain", settings.voice.audio_source.stereo_calibration[0].gain) ||
        !set("audio.stereo_calibration.left.delay_samples", settings.voice.audio_source.stereo_calibration[0].delay_samples) ||
        !set("audio.stereo_calibration.left.inverted", settings.voice.audio_source.stereo_calibration[0].inverted) ||
        !set("audio.stereo_calibration.right.gain", settings.voice.audio_source.stereo_calibration[1].gain) ||
        !set("audio.stereo_calibration.right.delay_samples", settings.voice.audio_source.stereo_calibration[1].delay_samples) ||
        !set("audio.stereo_calibration.right.inverted", settings.voice.audio_source.stereo_calibration[1].inverted) ||
        !set("voice.vad_enabled", settings.voice.vad_enabled) ||
        !set("voice.assistant.provider", std::string(assistant.provider == AssistantProvider::DeepSeek ?
                "deepseek" : "local")) ||
        !set("voice.assistant.port", assistant.port) ||
        !set("voice.assistant.model", assistant.model) ||
        !set("voice.assistant.deepseek_model", assistant.deepseek_model) ||
        !set("voice.assistant.local_server", path_text(assistant.local_server)) ||
        !set("voice.assistant.local_weights", path_text(assistant.local_weights)) ||
        !set("voice.assistant.local_gpu_layers", assistant.local_gpu_layers) ||
        !set("voice.vad_threshold", settings.voice.vad_threshold) ||
        !set("voice.preview_interval_seconds", settings.voice.preview_interval_seconds) ||
        !set("voice.refine", settings.voice.refine) || !set("voice.maximum_audio_seconds", settings.voice.maximum_audio_seconds) ||
        !set("voice.asr_model", path_text(settings.voice.asr_model)) || !set("voice.asr_lora", path_text(settings.voice.asr_lora)) ||
        !set("voice.tts_model_family", settings.voice.tts_model_family) ||
        !set("voice.tts_model", path_text(settings.voice.tts_model)) ||
        !set("voice.tts_voxcpm2_reference_wav", path_text(settings.voice.tts_voxcpm2_reference_wav)) ||
        !set("voice.tts_voxcpm2_style", settings.voice.tts_voxcpm2_style) ||
        (settings.voice.tts_gain_db && !set("voice.tts_gain_db", *settings.voice.tts_gain_db)) ||
        !set("voice.vad_model", path_text(settings.voice.vad_model)) ||
        !set("audio.transport", std::string(settings.voice.audio_source.use_quic ? "quic" : "ble")) ||
        !set("audio.ble_relay_port", settings.voice.audio_source.ble_relay_port) ||
        !set("audio.quic.bind", settings.voice.audio_source.quic_bind) ||
        !set("audio.quic.mdns_host", settings.voice.audio_source.quic_mdns_host) ||
        !set("audio.quic.server_name", settings.voice.audio_source.quic_server_name) ||
        !set("audio.quic.port", settings.voice.audio_source.quic_port) ||
        !set("audio.quic.certificate_thumbprint", settings.voice.audio_source.quic_certificate) ||
        !set("audio.quic.device_key", settings.voice.audio_source.quic_device_key) ||
        !set("audio.quic.uplink_format", std::string(settings.voice.audio_source.quic_pcm16_uplink ? "pcm16" : "opus")) ||
        !set("audio.quic.opus_jitter", std::string(settings.voice.audio_source.quic_adaptive_opus_jitter ? "adaptive" : "fixed")) ||
        !set("audio.quic.playback_rate_hz", settings.voice.audio_source.quic_playback_rate_hz) ||
        !set("audio.volume", settings.voice.audio_source.volume) ||
        !set("logging.level", std::string(base::log_level_name(settings.logging.level))) ||
        !set("logging.file", path_text(settings.logging.file)) ||
        !set("logging.max_size_mb", settings.logging.max_bytes / (1024 * 1024)) ||
        !set("logging.max_files", settings.logging.max_files) || !set("logging.console", settings.logging.console)) return false;
    return config.save(file, error);
}
}

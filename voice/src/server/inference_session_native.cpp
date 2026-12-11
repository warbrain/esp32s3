#include "server/inference_session.hpp"

#include "app/voice_runtime.hpp"
#include "engine/audio_duration.hpp"
#include "engine/asr_output_policy.hpp"

#include <audiocpp.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>
#include <utility>

namespace hmi::server
{
namespace
{
constexpr int sample_rate = 16000;
constexpr std::size_t maximum_synthesis_values = 16 * 1024 * 1024;
constexpr std::string_view asr_language = "zh";

bool fail(std::string *error, std::string message)
{
    if (error) *error = std::move(message);
    return false;
}

bool check(audiocpp_status status, const char *operation, std::string *error)
{
    if (status == AUDIOCPP_OK) return true;
    const auto detail = audiocpp_last_error();
    return fail(error, std::string(operation) + ": " +
        (detail && *detail ? detail : audiocpp_status_string(status)));
}

std::string utf8_path(const std::filesystem::path &path)
{
    const auto utf8 = path.u8string();
    return {utf8.begin(), utf8.end()};
}

struct ModelSession
{
    std::unique_ptr<audiocpp_model, decltype(&audiocpp_model_free)> model{nullptr, audiocpp_model_free};
    std::unique_ptr<audiocpp_session, decltype(&audiocpp_session_free)> session{nullptr, audiocpp_session_free};

    bool open(audiocpp_registry *registry, const std::filesystem::path &path, const char *family,
              const char *task, const app::VoiceOptions &voice, std::string *error)
    {
        if (session) return true;
        if (path.empty()) return fail(error, std::string(task) + " model path is required");
        // The SDK publishes global backend and load-progress state during cold initialization.
        static std::mutex model_loading;
        std::lock_guard loading(model_loading);
        audiocpp_model *loaded = nullptr;
        const audiocpp_model_config config{family, nullptr, nullptr, nullptr};
        const auto model_path = utf8_path(path);
        const auto loaded_status = audiocpp_model_load(registry, model_path.c_str(), &config, nullptr, &loaded);
        decltype(model) candidate(loaded, audiocpp_model_free);
        if (!check(loaded_status, "load model", error)) return false;

        std::unique_ptr<audiocpp_options, decltype(&audiocpp_options_free)> options(nullptr, audiocpp_options_free);
        if (std::string_view(task) == "asr" && (!voice.asr_lora.empty() || !voice.vad_model.empty()))
        {
            options.reset(audiocpp_options_create());
            if (!options) return fail(error, "cannot allocate ASR options");
            if (!voice.asr_lora.empty() &&
                !check(audiocpp_options_set(options.get(), "qwen3_asr.lora", utf8_path(voice.asr_lora).c_str()),
                       "set ASR adapter", error)) return false;
            if (!voice.vad_model.empty() &&
                !check(audiocpp_options_set(options.get(), "qwen3_asr.vad_model_path", utf8_path(voice.vad_model).c_str()),
                       "set VAD model", error)) return false;
        }
        audiocpp_session *opened = nullptr;
        const audiocpp_backend_config backend{voice.backend.c_str(), 0, voice.threads};
        const auto opened_status = audiocpp_session_create(candidate.get(), task, "offline", &backend,
                                                            options.get(), &opened);
        session.reset(opened);
        if (!check(opened_status, "open model session", error))
        {
            session.reset();
            return false;
        }
        model = std::move(candidate);
        return true;
    }

    void close() noexcept
    {
        session.reset();
        model.reset();
    }
};

using Request = std::unique_ptr<audiocpp_request, decltype(&audiocpp_request_free)>;
using Result = std::unique_ptr<audiocpp_result, decltype(&audiocpp_result_free)>;

bool run(audiocpp_session *session, const Request &request, Result &result, std::string *error)
{
    audiocpp_result *raw = nullptr;
    const auto status = audiocpp_session_run(session, request.get(), &raw);
    result.reset(raw);
    return check(status, "run inference", error) && (result || fail(error, "inference returned no result"));
}
}

struct InferenceSession::Impl
{
    std::mutex operation;
    mutable std::mutex health_mutex;
    InferenceHealth view;
    app::VoiceOptions options;
    std::unique_ptr<audiocpp_registry, decltype(&audiocpp_registry_free)> registry{nullptr, audiocpp_registry_free};
    ModelSession asr;
    ModelSession tts;

    struct Activity
    {
        Impl &owner;
        std::string error;
        Activity(Impl &value, const char *status) : owner(value)
        {
            std::lock_guard lock(owner.health_mutex);
            owner.view.busy = true;
            owner.view.status = status;
        }
        ~Activity()
        {
            std::lock_guard lock(owner.health_mutex);
            owner.view.busy = false;
            owner.view.error = std::move(error);
            owner.view.status = owner.view.error.empty() ? "Ready" : "Inference failed";
        }
    };

    void close()
    {
        tts.close();
        asr.close();
        registry.reset();
        std::lock_guard lock(health_mutex);
        view = {};
    }
};

InferenceSession::InferenceSession() : impl_(std::make_unique<Impl>()) {}
InferenceSession::~InferenceSession() = default;

bool InferenceSession::open(const app::VoiceOptions &options, std::string *error)
{
    std::lock_guard lock(impl_->operation);
    impl_->close();
    if (error) error->clear();
    static constexpr std::array<std::string_view, 9> backends{
        "best", "cpu", "cuda", "metal", "vulkan", "hip", "rocm", "webgpu", "sycl"};
    if (std::find(backends.begin(), backends.end(), options.backend) == backends.end() ||
        options.threads < 1 || options.threads > 256 ||
        options.maximum_audio_seconds < 1 || options.maximum_audio_seconds > engine::kMaximumAudioSeconds ||
        (options.tts_model_family != "qwen3_tts" && options.tts_model_family != "voxcpm2"))
        return fail(error, "invalid Voice inference options");

    audiocpp_registry *registry = nullptr;
    const auto status = audiocpp_registry_create(nullptr, &registry);
    impl_->registry.reset(registry);
    if (!check(status, "create native engine registry", error))
    {
        impl_->registry.reset();
        return false;
    }
    impl_->options = options;
    std::lock_guard state(impl_->health_mutex);
    impl_->view.ready = true;
    impl_->view.backend = options.backend;
    impl_->view.threads = options.threads;
    impl_->view.status = "Ready";
    return true;
}

void InferenceSession::close()
{
    std::lock_guard lock(impl_->operation);
    impl_->close();
}

bool InferenceSession::ready() const noexcept
{
    std::lock_guard lock(impl_->health_mutex);
    return impl_->view.ready;
}

InferenceHealth InferenceSession::health() const
{
    std::lock_guard lock(impl_->health_mutex);
    return impl_->view;
}

TranscriptionStatus InferenceSession::transcribe(std::span<const float> mono, engine::Transcript &out,
                                                 std::string *error)
{
    out = {};
    if (error) error->clear();
    std::lock_guard lock(impl_->operation);
    if (!impl_->registry)
    {
        fail(error, "Inference service is not open");
        return TranscriptionStatus::Unavailable;
    }
    const auto &options = impl_->options;
    if (mono.empty() || mono.size() > static_cast<std::size_t>(options.maximum_audio_seconds) * sample_rate ||
        !std::all_of(mono.begin(), mono.end(), [](float sample) {
            return std::isfinite(sample) && sample >= -1.0f && sample <= 1.0f;
        }))
    {
        fail(error, "ASR audio must contain finite normalized 16 kHz mono PCM, up to " +
            std::to_string(options.maximum_audio_seconds) + " seconds");
        return TranscriptionStatus::InvalidAudio;
    }
    Impl::Activity activity(*impl_, "Recognizing");
    const auto failed = [&] {
        fail(error, activity.error);
        return TranscriptionStatus::Failed;
    };
    if (!impl_->asr.open(impl_->registry.get(), options.asr_model, "qwen3_asr", "asr", options,
                         &activity.error)) return failed();
    {
        std::lock_guard state(impl_->health_mutex);
        impl_->view.asr_ready = true;
    }
    Request request(audiocpp_request_create(), audiocpp_request_free);
    Result result(nullptr, audiocpp_result_free);
    const auto window = std::to_string(engine::kAsrDecodeWindowSeconds);
    const char *chunk_mode = options.vad_model.empty() ? "fixed" : "vad";
    if (!request) activity.error = "cannot allocate ASR request";
    if (!request || !check(audiocpp_request_set_audio(request.get(), mono.data(), mono.size(), sample_rate, 1),
                           "set ASR audio", &activity.error) ||
        !check(audiocpp_request_set_option(request.get(), "audio_chunk_duration_sec", window.c_str()),
               "set ASR window", &activity.error) ||
        !check(audiocpp_request_set_option(request.get(), "audio_chunk_mode", chunk_mode),
               "set ASR chunk mode", &activity.error) ||
        !check(audiocpp_request_set_option(request.get(), "language", engine::detail::asr_prompt_language(asr_language).data()),
               "set ASR language", &activity.error) ||
        !run(impl_->asr.session.get(), request, result, &activity.error)) return failed();

    const char *text = nullptr;
    const auto status = audiocpp_result_text(result.get(), &text, nullptr);
    if (status != AUDIOCPP_ERR_NOT_AVAILABLE && !check(status, "read transcript", &activity.error)) return failed();
    if (text)
    {
        if (const char *rejection = engine::detail::asr_output_rejection(text, asr_language))
        {
            activity.error = rejection;
            return failed();
        }
        out.text = text;
    }
    out.final = true;
    return TranscriptionStatus::Success;
}

bool InferenceSession::synthesize(std::string_view text, audio::AudioBuffer &out, std::string *error)
{
    out = {};
    if (error) error->clear();
    std::lock_guard lock(impl_->operation);
    if (!impl_->registry) return fail(error, "Inference service is not open");
    if (text.empty() || text.find('\0') != std::string_view::npos) return fail(error, "TTS text must be nonempty UTF-8");
    Impl::Activity activity(*impl_, "Synthesizing");
    const auto &options = impl_->options;
    if (!impl_->tts.open(impl_->registry.get(), options.tts_model, options.tts_model_family.c_str(), "tts", options,
                         &activity.error)) return fail(error, activity.error);
    {
        std::lock_guard state(impl_->health_mutex);
        impl_->view.tts_ready = impl_->view.tts_model_ready = true;
    }
    Request request(audiocpp_request_create(), audiocpp_request_free);
    Result result(nullptr, audiocpp_result_free);
    const bool qwen = options.tts_model_family == "qwen3_tts";
    const std::string input = options.tts_voxcpm2_style.empty() || qwen
        ? std::string(text) : "(" + options.tts_voxcpm2_style + ")" + std::string(text);
    if (!request) activity.error = "cannot allocate TTS request";
    if (!request || !check(audiocpp_request_set_text(request.get(), input.c_str(), qwen ? "auto" : nullptr),
                           "set TTS text", &activity.error) ||
        (qwen && !check(audiocpp_request_set_voice_id(request.get(), "serena"), "set TTS voice", &activity.error)) ||
        (qwen && !options.tts_voxcpm2_style.empty() &&
         !check(audiocpp_request_set_option(request.get(), "instruction", options.tts_voxcpm2_style.c_str()),
                "set TTS instruction", &activity.error)) ||
        !run(impl_->tts.session.get(), request, result, &activity.error)) return fail(error, activity.error);

    const float *samples = nullptr;
    std::size_t frames = 0;
    int rate = 0, channels = 0;
    if (!check(audiocpp_result_audio(result.get(), &samples, &frames, &rate, &channels),
               "read synthesized audio", &activity.error)) return fail(error, activity.error);
    if (!samples || frames == 0 || channels != 1 || frames > maximum_synthesis_values ||
        rate <= 0 || !std::all_of(samples, samples + frames, [](float value) { return std::isfinite(value); }))
    {
        activity.error = "invalid synthesized PCM";
        return fail(error, activity.error);
    }
    out.samples.assign(samples, samples + frames);
    out.channels = channels;
    out.sample_rate = rate;
    return true;
}
}

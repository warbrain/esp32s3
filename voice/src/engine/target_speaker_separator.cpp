#include "engine/target_speaker_separator.hpp"

#include "base/project_paths.hpp"
#include "engine/native_client.hpp"
#include "engine/sdk_library.hpp"
#include "engine/sdk_session.hpp"
#include "engine/sdk_threads.hpp"

#include <audiocpp_hmi.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <string_view>

namespace hmi::engine
{
namespace
{
constexpr int sample_rate = 16000;

bool fail(std::string *error, const std::string &message)
{
    if (error) *error = message;
    return false;
}

bool finite(float sample) noexcept { return std::isfinite(sample); }
}

struct TargetSpeakerSeparator::Impl
{
    HMODULE module = nullptr;
    audiocpp_session *session = nullptr;
    std::string backend;
    int threads = 0;
    detail::SessionApi sessions;
    decltype(&::audiocpp_registry_create) registry_create = nullptr;
    decltype(&::audiocpp_registry_free) registry_free = nullptr;
    decltype(&::audiocpp_model_load) model_load = nullptr;
    decltype(&::audiocpp_model_free) model_free = nullptr;
    decltype(&::audiocpp_request_create) request_create = nullptr;
    decltype(&::audiocpp_request_free) request_free = nullptr;
    decltype(&::audiocpp_request_set_audio) request_set_audio = nullptr;
    decltype(&::audiocpp_request_set_option) request_set_option = nullptr;
    decltype(&::audiocpp_session_run) session_run = nullptr;
    decltype(&::audiocpp_result_free) result_free = nullptr;
    decltype(&::audiocpp_result_named_audio_count) named_audio_count = nullptr;
    decltype(&::audiocpp_result_named_audio) named_audio = nullptr;
    decltype(&::audiocpp_named_audio_to_16k_mono) named_audio_to_16k_mono = nullptr;

    ~Impl()
    {
        if (session) sessions.free(session);
        if (module) FreeLibrary(module);
    }

    bool bind(std::string *error)
    {
        const auto symbol = [this, error]<class Function>(Function &function, const char *name) {
            function = std::bit_cast<Function>(GetProcAddress(module, name));
            return function != nullptr ||
                fail(error, "native separation interface missing: " + detail::native_diagnostic(name));
        };
        return symbol(sessions.create, "audiocpp_session_create") &&
            symbol(sessions.free, "audiocpp_session_free") &&
            symbol(sessions.last_error, "audiocpp_last_error") &&
            symbol(registry_create, "audiocpp_registry_create") &&
            symbol(registry_free, "audiocpp_registry_free") &&
            symbol(model_load, "audiocpp_model_load") &&
            symbol(model_free, "audiocpp_model_free") &&
            symbol(request_create, "audiocpp_request_create") &&
            symbol(request_free, "audiocpp_request_free") &&
            symbol(request_set_audio, "audiocpp_request_set_audio") &&
            symbol(request_set_option, "audiocpp_request_set_option") &&
            symbol(session_run, "audiocpp_session_run") &&
            symbol(result_free, "audiocpp_result_free") &&
            symbol(named_audio_count, "audiocpp_result_named_audio_count") &&
            symbol(named_audio, "audiocpp_result_named_audio") &&
            symbol(named_audio_to_16k_mono, "audiocpp_named_audio_to_16k_mono");
    }

    bool check(audiocpp_status status, const char *operation, std::string *error) const
    {
        if (status == AUDIOCPP_OK) return true;
        const auto *message = sessions.last_error();
        return fail(error, std::string(operation) + ": " +
            (message && *message ? detail::native_diagnostic(message) : "native separation failed"));
    }
};

TargetSpeakerSeparator::TargetSpeakerSeparator() = default;
TargetSpeakerSeparator::~TargetSpeakerSeparator() = default;

bool TargetSpeakerSeparator::open(Client &client, const std::filesystem::path &model, const std::string &backend,
                                  int threads, std::string *error)
{
    impl_.reset();
    if (!client.ready()) return fail(error, "separation requires an open native engine");
    std::filesystem::path resolved;
    if (!base::resolve_project_path(model, base::process_directory(), resolved, error)) return false;
    std::error_code code;
    if (!std::filesystem::is_regular_file(resolved, code))
        return fail(error, "TF-GridNet model file is unavailable");
    const auto utf8 = resolved.generic_u8string();
    const std::string path(utf8.begin(), utf8.end());

    auto pending = std::make_unique<Impl>();
    pending->module = detail::retain_sdk_library(client.module_handle());
    if (!pending->module) return fail(error, "cannot retain native separation engine");
    if (!pending->bind(error)) return false;

    const detail::ScopedSdkThreads thread_limit(threads);
    // Keep the optional family outside the primary ASR/TTS registry allowlist.
    audiocpp_registry *registry_handle = nullptr;
    const auto registry_status = pending->registry_create(nullptr, &registry_handle);
    const std::unique_ptr<audiocpp_registry, decltype(pending->registry_free)> registry(
        registry_handle, pending->registry_free);
    if (!pending->check(registry_status, "open separation registry", error)) return false;
    if (!registry) return fail(error, "native separation returned no registry");

    audiocpp_model_config config{};
    config.family_hint = "tf_gridnet";
    audiocpp_model *loaded = nullptr;
    const auto status = pending->model_load(registry.get(), path.c_str(), &config, nullptr, &loaded);
    const std::unique_ptr<audiocpp_model, decltype(pending->model_free)> owned(loaded, pending->model_free);
    if (!pending->check(status, "load TF-GridNet", error)) return false;
    if (!owned) return fail(error, "native separation returned no model");
    if (!detail::create_sdk_session(pending->sessions, owned.get(), "sep", "offline", backend,
            threads, &pending->session, error, &pending->backend)) return false;
    pending->threads = threads;
    impl_ = std::move(pending);
    return true;
}

bool TargetSpeakerSeparator::ready() const noexcept { return impl_ != nullptr; }

std::string_view TargetSpeakerSeparator::backend() const noexcept
{
    return impl_ ? std::string_view(impl_->backend) : std::string_view{};
}

bool TargetSpeakerSeparator::separate(std::span<const float> pcm16k,
    std::array<std::vector<float>, 2> &tracks16k, std::string *error)
{
    for (auto &track : tracks16k) track.clear();
    if (!ready()) return fail(error, "separation session is not open");
    if (pcm16k.empty() || pcm16k.size() > kTargetSpeakerMaximumFrames ||
        !std::all_of(pcm16k.begin(), pcm16k.end(), finite))
        return fail(error, "offline separation requires finite mono PCM of up to 8 seconds");

    const auto &api = *impl_;
    const detail::ScopedSdkThreads thread_limit(api.threads);
    const std::unique_ptr<audiocpp_request, decltype(api.request_free)> request(api.request_create(), api.request_free);
    if (!request) return fail(error, "cannot allocate separation request");
    if (!api.check(api.request_set_audio(request.get(), pcm16k.data(), pcm16k.size(), sample_rate, 1),
            "set separation audio", error) ||
        !api.check(api.request_set_option(request.get(), "audio_chunk_duration_sec", "0"),
            "select whole-file separation", error) ||
        !api.check(api.request_set_option(request.get(), "normalize_output", "false"),
            "retain separated audio level", error)) return false;

    audiocpp_result *raw = nullptr;
    const auto status = api.session_run(api.session, request.get(), &raw);
    const std::unique_ptr<audiocpp_result, decltype(api.result_free)> result(raw, api.result_free);
    if (!api.check(status, "run TF-GridNet", error)) return false;
    if (!result || api.named_audio_count(result.get()) != tracks16k.size())
        return fail(error, "TF-GridNet must return exactly two named tracks");

    const std::array<std::string_view, 2> names{"speaker_1", "speaker_2"};
    std::array<std::vector<float>, 2> separated;
    for (std::size_t index = 0; index < separated.size(); ++index)
    {
        const char *name = nullptr;
        const float *samples = nullptr;
        std::size_t frames = 0;
        int rate = 0;
        int channels = 0;
        if (!api.check(api.named_audio(result.get(), index, &name, &samples, &frames, &rate, &channels),
                "read separated track", error)) return false;

        if (!name || names[index] != name || !samples || channels != 1 ||
            (rate != 8000 && rate != sample_rate))
            return fail(error, "invalid TF-GridNet track format");
        const auto expected = rate == sample_rate ? pcm16k.size() : (pcm16k.size() + 1) / 2;
        if (frames != expected || !std::all_of(samples, samples + frames, finite))
            return fail(error, "TF-GridNet track differs from the input duration or contains invalid samples");

        if (rate != sample_rate)
        {
            if (!api.check(api.named_audio_to_16k_mono(result.get(), index), "resample separated track", error) ||
                !api.check(api.named_audio(result.get(), index, nullptr, &samples, &frames, &rate, &channels),
                    "read resampled track", error)) return false;
            if (!samples || rate != sample_rate || channels != 1 || frames != 2 * expected ||
                !std::all_of(samples, samples + frames, finite))
                return fail(error, "invalid resampled TF-GridNet track");
        }

        // The 8 kHz round trip adds one sample when the source length is odd.
        separated[index].assign(samples, samples + pcm16k.size());
    }

    // Restore the original mixture level with one shared gain. Independent
    // normalization could amplify the residual signal in a nearly silent lane.
    double projection = 0.0;
    double reconstructed_energy = 0.0;
    double peak = 0.0;
    for (std::size_t frame = 0; frame < pcm16k.size(); ++frame)
    {
        const double first = separated[0][frame];
        const double second = separated[1][frame];
        const double mixture = first + second;
        projection += static_cast<double>(pcm16k[frame]) * mixture;
        reconstructed_energy += mixture * mixture;
        peak = std::max({peak, std::abs(first), std::abs(second)});
    }
    if (reconstructed_energy <= 1e-12 || projection <= 0.0)
        return fail(error, "TF-GridNet tracks could not reconstruct the mixture level");
    const double gain = std::min(projection / reconstructed_energy, 0.999 / peak);
    for (auto &track : separated)
        for (auto &sample : track)
            sample = static_cast<float>(sample * gain);

    tracks16k = std::move(separated);
    if (error) error->clear();
    return true;
}
}

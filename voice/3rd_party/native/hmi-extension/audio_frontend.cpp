// HMI AUDIO: streaming Silero VAD with PCM passthrough.
#include "audio_frontend.hpp"

#include "engine/framework/assets/tensor_source.h"
#include "engine/framework/core/execution_context.h"
#include "engine/framework/debug/trace.h"
#include "engine/models/silero_vad/assets.h"
#include "engine/models/silero_vad/runtime.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <stdexcept>
#include <utility>

namespace engine::capi {
namespace {

// HMI TELEMETRY: processing timings, separate from VAD decisions.
using Clock = std::chrono::steady_clock;
constexpr std::size_t kVadChunkFrames = 512;
constexpr std::size_t kDefaultMaxFrames = 480000;
constexpr std::size_t kMaximumFrames = 960000;

double milliseconds(Clock::time_point start) noexcept {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

class AccumulateTime {
public:
    explicit AccumulateTime(double & total) noexcept : total_(total), start_(Clock::now()) {}
    ~AccumulateTime() { total_ += milliseconds(start_); }
private:
    double & total_;
    Clock::time_point start_;
};

bool enabled_path(const char * path) noexcept {
    return path != nullptr && path[0] != '\0';
}

}  // namespace

struct AudioFrontend::State {
    std::unique_ptr<core::ExecutionContext> vad_context;
    std::unique_ptr<models::silero_vad::SileroRuntime> vad;
    models::silero_vad::SileroVADConfig vad_config;
    runtime::AudioChunk vad_chunk;
    std::size_t vad_pending = 0;
    std::size_t max_frames = kDefaultMaxFrames;
    audiocpp_audio_frontend_statistics measured{};

    explicit State(const audiocpp_audio_frontend_config & config) {
        if (config.struct_size < sizeof(config)) {
            throw std::invalid_argument("audio frontend config struct_size is too small");
        }
        if (config.cpu_threads > 256) {
            throw std::invalid_argument("audio frontend cpu_threads must not exceed 256");
        }
        if (!std::isfinite(config.vad_threshold) || config.vad_threshold < 0.0F || config.vad_threshold >= 1.0F) {
            throw std::invalid_argument("audio frontend vad_threshold must be zero or between zero and one");
        }
        max_frames = config.max_frames == 0 ? kDefaultMaxFrames : config.max_frames;
        if (max_frames > kMaximumFrames) {
            throw std::invalid_argument("audio frontend max_frames exceeds sixty seconds");
        }
        core::BackendConfig backend;
        backend.type = core::BackendType::Cpu;
        backend.threads = config.cpu_threads == 0 ? 1 : static_cast<int>(config.cpu_threads);
        vad_config.threshold = config.vad_threshold == 0.0F ? 0.35F : config.vad_threshold;
        if (enabled_path(config.vad_model_path)) {
            const auto start = Clock::now();
            const auto paths = models::silero_vad::resolve_silero_assets(std::filesystem::u8path(config.vad_model_path));
            auto weights = models::silero_vad::load_silero_weights_cached(paths.checkpoint_path);
            vad_context = std::make_unique<core::ExecutionContext>(backend);
            vad = std::make_unique<models::silero_vad::SileroRuntime>(
                std::move(weights), *vad_context, assets::TensorStorageType::F32);
            vad->prepare(16000);
            vad_chunk.sample_rate = 16000;
            vad_chunk.channels = 1;
            vad_chunk.samples.resize(kVadChunkFrames);
            debug::timing_log_scalar("audio_frontend.vad.load_ms", milliseconds(start));
        }
        reset(0);
    }

    void reset(std::uint64_t request_id) {
        measured = {};
        measured.struct_size = static_cast<std::uint32_t>(sizeof(measured));
        measured.version = AUDIOCPP_AUDIO_FRONTEND_STATISTICS_VERSION;
        measured.request_id = request_id;
        if (vad) measured.flags |= AUDIOCPP_AUDIO_FRONTEND_VAD_ENABLED;
        vad_pending = 0;
        vad_chunk.start_sample = 0;
        try {
            if (vad) vad->reset();
        } catch (...) {
            measured.flags |= AUDIOCPP_AUDIO_FRONTEND_FAILED;
            throw;
        }
    }

    void require_mutable() const {
        if ((measured.flags & AUDIOCPP_AUDIO_FRONTEND_FAILED) != 0) {
            throw std::runtime_error("audio frontend failed; reset is required");
        }
        if ((measured.flags & AUDIOCPP_AUDIO_FRONTEND_FINISHED) != 0) {
            throw std::invalid_argument("audio frontend request is already finished");
        }
    }

    void run_vad_chunk(std::size_t actual_frames) {
        AccumulateTime timer(measured.vad_ms);
        const auto event = vad->process_chunk(vad_chunk, vad_config);
        (void)event;
        const float probability = vad->last_probability();
        if (!std::isfinite(probability)) throw std::runtime_error("audio frontend VAD returned non-finite probability");
        measured.latest_vad_probability = probability;
        measured.max_vad_probability = std::max(measured.max_vad_probability, probability);
        ++measured.vad_chunks;
        if (probability >= vad_config.threshold) {
            ++measured.voiced_chunks;
            measured.voiced_frames += actual_frames;
            measured.speech_seen = 1;
        } else if (probability >= vad_config.threshold * 0.5F) {
            ++measured.uncertain_chunks;
        }
        measured.speech_active = vad->speech_active() ? 1U : 0U;
        vad_chunk.start_sample += static_cast<std::int64_t>(kVadChunkFrames);
        vad_pending = 0;
    }

    void analyze(const std::vector<float> & output) {
        if (!vad) return;
        std::size_t offset = 0;
        while (offset < output.size()) {
            const auto count = std::min(kVadChunkFrames - vad_pending, output.size() - offset);
            std::copy_n(output.data() + offset, count, vad_chunk.samples.data() + vad_pending);
            vad_pending += count;
            offset += count;
            if (vad_pending == kVadChunkFrames) run_vad_chunk(kVadChunkFrames);
        }
    }

    void finish_vad() {
        if (!vad) return;
        if (vad_pending > 0) {
            const auto actual_frames = vad_pending;
            std::fill(vad_chunk.samples.begin() + static_cast<std::ptrdiff_t>(vad_pending), vad_chunk.samples.end(), 0.0F);
            run_vad_chunk(actual_frames);
        }
        AccumulateTime timer(measured.vad_ms);
        (void)vad->finalize_stream(vad_config);
        measured.speech_active = 0;
    }
};

AudioFrontend::AudioFrontend(const audiocpp_audio_frontend_config & config) : state_(std::make_unique<State>(config)) {}
AudioFrontend::~AudioFrontend() = default;

void AudioFrontend::reset(std::uint64_t request_id) {
    state_->reset(request_id);
}

std::vector<float> AudioFrontend::push(const float * samples, std::size_t frames) {
    auto & state = *state_;
    state.require_mutable();
    if (frames > 0 && samples == nullptr) throw std::invalid_argument("audio frontend samples must be non-null");
    if (frames > state.max_frames - static_cast<std::size_t>(state.measured.input_frames)) {
        throw std::invalid_argument("audio frontend request exceeds max_frames");
    }
    for (std::size_t i = 0; i < frames; ++i) {
        if (!std::isfinite(samples[i])) throw std::invalid_argument("audio frontend PCM must be finite");
    }
    AccumulateTime timer(state.measured.wall_ms);
    try {
        std::vector<float> output;
        if (frames > 0) output.assign(samples, samples + frames);
        state.measured.input_frames += frames;
        state.analyze(output);
        state.measured.output_frames += output.size();
        return output;
    } catch (...) {
        state.measured.flags |= AUDIOCPP_AUDIO_FRONTEND_FAILED;
        throw;
    }
}

void AudioFrontend::finish() {
    auto & state = *state_;
    if ((state.measured.flags & AUDIOCPP_AUDIO_FRONTEND_FINISHED) != 0) return;
    state.require_mutable();
    AccumulateTime timer(state.measured.wall_ms);
    try {
        state.finish_vad();
        state.measured.flags |= AUDIOCPP_AUDIO_FRONTEND_FINISHED;
    } catch (...) {
        state.measured.flags |= AUDIOCPP_AUDIO_FRONTEND_FAILED;
        throw;
    }
}

audiocpp_audio_frontend_statistics AudioFrontend::statistics() const noexcept {
    auto measured = state_->measured;
    measured.pending_frames = measured.input_frames - measured.output_frames;
    return measured;
}

}  // namespace engine::capi

#include "ww_runner.h"

#include <cstdint>
#include <cstring>
#include <new>
#include <optional>

#include "tensorflow/lite/micro/micro_allocator.h"
#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/micro_resource_variable.h"
#include "tensorflow/lite/micro/schema/schema_generated.h"

#include "ww_detector.h"
#include "ww_frontend.h"

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#else
#include <cstdio>
#endif

extern "C" {
extern const uint8_t voice_hey_jarvis_tflite_start[];
extern const uint8_t voice_hey_jarvis_tflite_end[];
}

namespace {

constexpr size_t kAlignment = 16;
// The ESPHome manifest requests 22,860 bytes. Allow for this target's
// scratch buffers and allocator overhead, up to the upstream 2x ceiling.
constexpr size_t kArenaSizes[] = {22864, 34304, 45728};
constexpr int kResourceVariables = 6;
constexpr uint32_t kSampleRate = 16000;
using Resolver = tflite::MicroMutableOpResolver<12>;

#ifdef ESP_PLATFORM
constexpr char kTag[] = "voice_wakeword";
constexpr size_t kSamplesPerInference = 480;
#define WW_LOGE(...) ESP_LOGE(kTag, __VA_ARGS__)

uint8_t *allocate_arena(size_t bytes)
{
    return static_cast<uint8_t *>(heap_caps_aligned_alloc(kAlignment, bytes,
                                                         MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
}

void free_arena(uint8_t *arena) { heap_caps_free(arena); }
#else
#define WW_LOGE(...) (std::fprintf(stderr, "voice_wakeword: " __VA_ARGS__), std::fputc('\n', stderr))

uint8_t *allocate_arena(size_t bytes)
{
    return static_cast<uint8_t *>(::operator new(bytes, std::align_val_t{kAlignment}, std::nothrow));
}

void free_arena(uint8_t *arena) { ::operator delete(arena, std::align_val_t{kAlignment}); }
#endif

bool register_ops(Resolver &ops)
{
    return ops.AddCallOnce() == kTfLiteOk && ops.AddVarHandle() == kTfLiteOk &&
           ops.AddReshape() == kTfLiteOk && ops.AddReadVariable() == kTfLiteOk &&
           ops.AddConcatenation() == kTfLiteOk && ops.AddStridedSlice() == kTfLiteOk &&
           ops.AddAssignVariable() == kTfLiteOk && ops.AddConv2D() == kTfLiteOk &&
           ops.AddDepthwiseConv2D() == kTfLiteOk && ops.AddFullyConnected() == kTfLiteOk &&
           ops.AddLogistic() == kTfLiteOk && ops.AddQuantize() == kTfLiteOk;
}

bool check_tensor(const TfLiteTensor *tensor, TfLiteType type, size_t bytes,
                  float scale, int zero_point, const int *shape, int rank)
{
    if (tensor == nullptr || tensor->data.raw == nullptr || tensor->dims == nullptr ||
        tensor->type != type || tensor->bytes != bytes || tensor->dims->size != rank ||
        tensor->params.scale != scale || tensor->params.zero_point != zero_point) {
        return false;
    }
    for (int i = 0; i < rank; ++i) {
        if (tensor->dims->data[i] != shape[i]) {
            return false;
        }
    }
    return true;
}

} // namespace

struct ww_runner {
    ww_frontend_t *frontend = nullptr;
    ww_detector_t detector = {};
    const tflite::Model *model = nullptr;
    uint8_t *arena = nullptr;
    size_t arena_bytes = 0;
    Resolver resolver;
    std::optional<tflite::MicroInterpreter> interpreter;
    int8_t *input = nullptr;
    const uint8_t *output = nullptr;
    void (*score_hook)(void *, float) = nullptr;
    void *score_ctx = nullptr;
    size_t pending = 0;
    bool listening = true;
    bool suppressed = false;
    bool ready = false;
    bool fired = false;

#ifdef ESP_PLATFORM
    uint64_t inference_us = 0;
    uint64_t feed_us = 0;
    uint64_t fed_frames = 0;
    uint32_t inference_max_us = 0;
    uint32_t inferences = 0;
    bool first_report = true;
#endif

    ~ww_runner()
    {
        interpreter.reset();
        free_arena(arena);
        ww_frontend_destroy(frontend);
    }
};

namespace {

bool init_interpreter(ww_runner_t &runner)
{
    runner.interpreter.reset();
    // A partial TFLM setup can leave registrations unwritten. Keep them
    // null so its destructor can safely unwind a failed allocation.
    std::memset(runner.arena, 0, runner.arena_bytes);
    auto *allocator = tflite::MicroAllocator::Create(runner.arena, runner.arena_bytes);
    if (allocator == nullptr) {
        return false;
    }
    auto *variables = tflite::MicroResourceVariables::Create(allocator, kResourceVariables);
    if (variables == nullptr) {
        return false;
    }
    auto &interpreter = runner.interpreter.emplace(runner.model, runner.resolver, allocator, variables);
    if (interpreter.AllocateTensors() != kTfLiteOk ||
        interpreter.inputs_size() != 1 || interpreter.outputs_size() != 1) {
        return false;
    }
    constexpr int input_shape[] = {1, WW_MODEL_STRIDE, WW_MODEL_FEATURES};
    constexpr int output_shape[] = {1, 1};
    auto *input = interpreter.input(0);
    const auto *output = interpreter.output(0);
    if (!check_tensor(input, kTfLiteInt8, WW_MODEL_INPUT_BYTES, WW_MODEL_INPUT_SCALE,
                      WW_MODEL_INPUT_ZERO_POINT, input_shape, 3) ||
        !check_tensor(output, kTfLiteUInt8, 1, WW_MODEL_OUTPUT_SCALE,
                      WW_MODEL_OUTPUT_ZERO_POINT, output_shape, 2)) {
        return false;
    }
    runner.input = input->data.int8;
    runner.output = output->data.uint8;
    return true;
}

void clear_stream(ww_runner_t &runner)
{
    ww_frontend_reset(runner.frontend);
    ww_detector_reset(&runner.detector);
    runner.pending = 0;
    runner.fired = false;
    // All six CALL_ONCE initial tensors contain their int8 zero point.
    // Reset restores those values in place through MicroResourceVariables.
    if (runner.ready && runner.interpreter->Reset() != kTfLiteOk) {
        runner.ready = false;
        WW_LOGE("stream reset failed");
    }
}

#ifdef ESP_PLATFORM
void report_cost(ww_runner_t &runner)
{
    if (runner.inferences < (runner.first_report ? 500u : 20000u)) {
        return;
    }
    ESP_LOGI(kTag, "hey_jarvis_timing inferences=%lu infer_avg_us=%lu infer_max_us=%lu feed_avg_us=%lu",
             (unsigned long)runner.inferences, (unsigned long)(runner.inference_us / runner.inferences),
             (unsigned long)runner.inference_max_us,
             (unsigned long)(runner.feed_us * kSamplesPerInference / runner.fed_frames));
    runner.inference_us = runner.feed_us = runner.fed_frames = 0;
    runner.inference_max_us = runner.inferences = 0;
    runner.first_report = false;
}
#endif

void on_features(void *ctx, const int8_t features[WW_MODEL_FEATURES])
{
    auto &runner = *static_cast<ww_runner_t *>(ctx);
    if (!runner.ready) {
        return;
    }
    std::memcpy(runner.input + runner.pending * WW_MODEL_FEATURES, features, WW_MODEL_FEATURES);
    if (++runner.pending < WW_MODEL_STRIDE) {
        ww_detector_tick(&runner.detector);
        return;
    }
    runner.pending = 0;
#ifdef ESP_PLATFORM
    const int64_t start = esp_timer_get_time();
#endif
    if (runner.interpreter->Invoke() != kTfLiteOk) {
        runner.ready = false;
        WW_LOGE("inference failed");
        return;
    }
#ifdef ESP_PLATFORM
    const auto elapsed = static_cast<uint32_t>(esp_timer_get_time() - start);
    runner.inference_us += elapsed;
    if (elapsed > runner.inference_max_us) {
        runner.inference_max_us = elapsed;
    }
    ++runner.inferences;
#endif
    const uint8_t score = *runner.output;
    if (runner.score_hook != nullptr) {
        runner.score_hook(runner.score_ctx, static_cast<float>(score) / 255.0f);
    }
    runner.fired |= ww_detector_push(&runner.detector, score);
}

} // namespace

ww_runner_t *ww_runner_create(const ww_config_t *cfg)
{
    if (cfg != nullptr && (cfg->sample_rate_hz != kSampleRate || cfg->vad != WW_VAD_ENERGY)) {
        return nullptr;
    }
    const auto *data = voice_hey_jarvis_tflite_start;
    const auto model_bytes = reinterpret_cast<uintptr_t>(voice_hey_jarvis_tflite_end) -
                             reinterpret_cast<uintptr_t>(data);
    if (model_bytes < 8 || !tflite::ModelBufferHasIdentifier(data)) {
        return nullptr;
    }
    const auto *model = tflite::GetModel(data);
    if (model->version() != TFLITE_SCHEMA_VERSION) {
        return nullptr;
    }
    auto *runner = new (std::nothrow) ww_runner_t();
    if (runner == nullptr) {
        return nullptr;
    }
    runner->model = model;
    runner->frontend = ww_frontend_create();
    if (runner->frontend == nullptr || !register_ops(runner->resolver)) {
        delete runner;
        return nullptr;
    }

    for (size_t bytes : kArenaSizes) {
        runner->arena = allocate_arena(bytes);
        runner->arena_bytes = bytes;
        if (runner->arena != nullptr && init_interpreter(*runner)) {
            runner->ready = true;
            break;
        }
        runner->interpreter.reset();
        free_arena(runner->arena);
        runner->arena = nullptr;
    }
    if (!runner->ready) {
        WW_LOGE("model allocation or tensor validation failed");
        delete runner;
        return nullptr;
    }

    // Run CALL_ONCE and confirm every operator executes before reporting ready.
    std::memset(runner->input, WW_MODEL_INPUT_ZERO_POINT, WW_MODEL_INPUT_BYTES);
    if (runner->interpreter->Invoke() != kTfLiteOk) {
        WW_LOGE("startup inference failed");
        delete runner;
        return nullptr;
    }
    clear_stream(*runner);
    if (!runner->ready) {
        delete runner;
        return nullptr;
    }
#ifdef ESP_PLATFORM
    ESP_LOGI(kTag, "hey_jarvis_ready model_bytes=%u arena_bytes=%u arena_used_bytes=%u cutoff=%u window=%u",
             (unsigned)model_bytes, (unsigned)runner->arena_bytes,
             (unsigned)runner->interpreter->arena_used_bytes(),
             (unsigned)WW_DETECTOR_CUTOFF, (unsigned)WW_DETECTOR_WINDOW);
#endif
    return runner;
}

void ww_runner_destroy(ww_runner_t *runner) { delete runner; }

void ww_runner_reset(ww_runner_t *runner)
{
    if (runner == nullptr) {
        return;
    }
    if (!runner->ready) {
        runner->ready = init_interpreter(*runner);
    }
    clear_stream(*runner);
}

ww_event_t ww_runner_feed(ww_runner_t *runner, const int16_t *pcm, size_t frames)
{
    if (runner == nullptr || pcm == nullptr || frames == 0 || !runner->ready ||
        !runner->listening || runner->suppressed) {
        return WW_EVENT_NONE;
    }
    runner->fired = false;
#ifdef ESP_PLATFORM
    const int64_t start = esp_timer_get_time();
#endif
    ww_frontend_push(runner->frontend, pcm, frames, on_features, runner);
#ifdef ESP_PLATFORM
    runner->feed_us += static_cast<uint64_t>(esp_timer_get_time() - start);
    runner->fed_frames += frames;
    report_cost(*runner);
#endif
    return runner->fired ? WW_EVENT_WAKE : WW_EVENT_NONE;
}

void ww_runner_set_listening(ww_runner_t *runner, bool on)
{
    if (runner != nullptr && runner->listening != on) {
        runner->listening = on;
        if (!on) {
            clear_stream(*runner);
        }
    }
}

void ww_runner_set_suppressed(ww_runner_t *runner, bool on)
{
    if (runner != nullptr && runner->suppressed != on) {
        runner->suppressed = on;
        if (on) {
            clear_stream(*runner);
        }
    }
}

bool ww_runner_ok(ww_runner_t *runner) { return runner != nullptr && runner->ready; }

void ww_runner_set_score_hook(ww_runner_t *runner, void (*fn)(void *, float), void *ctx)
{
    if (runner != nullptr) {
        runner->score_hook = fn;
        runner->score_ctx = ctx;
    }
}

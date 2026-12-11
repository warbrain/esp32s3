#include "engine/speaker_embedding.hpp"

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <exception>

namespace hmi::engine
{
namespace
{
constexpr std::string_view kRuntimeVersion = "2.0.2";
constexpr std::string_view kSupportedModels[] = {
    "e6af4d4c444f3dab01d991bb9b7d5af98eb979e329f6c8880a19d5553561ed25",
    "f682b514c05d947ee3fa91cd6ec6c5c7543479a128373fa29b1faedccd21fd11"
};

// The speaker and online-stream subset of sherpa-onnx 2.0.2's C ABI.
// https://github.com/k2-fsa/sherpa-onnx/blob/v2.0.2/sherpa-onnx/c-api/c-api.h
// Keep the dependency optional at build time. Check the runtime version before
// passing an ABI struct to the DLL.
struct SherpaExtractor;
struct SherpaStream;
struct SherpaExtractorConfig
{
    const char *model;
    std::int32_t num_threads;
    std::int32_t debug;
    const char *provider;
};

bool fail(std::string *error, const char *message)
{
    if (error) *error = message;
    return false;
}

template<class Function>
bool bind_symbol(HMODULE module, Function &function, const char *symbol) noexcept
{
    function = std::bit_cast<Function>(GetProcAddress(module, symbol));
    return function != nullptr;
}

std::string model_digest(HANDLE file)
{
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || (size.QuadPart != 28281138 && size.QuadPart != 28281139)) return {};
    const std::unique_ptr<void, decltype(&CloseHandle)> mapping(
        CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr), CloseHandle);
    if (!mapping) return {};
    const std::unique_ptr<void, decltype(&UnmapViewOfFile)> bytes(
        MapViewOfFile(mapping.get(), FILE_MAP_READ, 0, 0, 0), UnmapViewOfFile);
    if (!bytes) return {};

    BCRYPT_ALG_HANDLE algorithm = nullptr;
    if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) return {};
    std::array<UCHAR, 32> digest{};
    const auto status = BCryptHash(algorithm, nullptr, 0, static_cast<PUCHAR>(bytes.get()),
                                   static_cast<ULONG>(size.QuadPart), digest.data(),
                                   static_cast<ULONG>(digest.size()));
    BCryptCloseAlgorithmProvider(algorithm, 0);
    if (!BCRYPT_SUCCESS(status)) return {};

    constexpr char hex[] = "0123456789abcdef";
    std::string result;
    result.reserve(digest.size() * 2);
    for (const UCHAR byte : digest)
    {
        result.push_back(hex[byte >> 4]);
        result.push_back(hex[byte & 0x0f]);
    }
    return result;
}
}

struct SpeakerEmbedding::Impl
{
    HMODULE module = nullptr;
    const SherpaExtractor *extractor = nullptr;
    std::string model_id;
    const char *(*version)() = nullptr;
    const SherpaExtractor *(*create)(const SherpaExtractorConfig *) = nullptr;
    void (*destroy)(const SherpaExtractor *) = nullptr;
    std::int32_t (*dimension)(const SherpaExtractor *) = nullptr;
    const SherpaStream *(*create_stream)(const SherpaExtractor *) = nullptr;
    void (*destroy_stream)(const SherpaStream *) = nullptr;
    void (*accept)(const SherpaStream *, std::int32_t, const float *, std::int32_t) = nullptr;
    void (*finish)(const SherpaStream *) = nullptr;
    std::int32_t (*is_ready)(const SherpaExtractor *, const SherpaStream *) = nullptr;
    const float *(*compute)(const SherpaExtractor *, const SherpaStream *) = nullptr;
    void (*destroy_embedding)(const float *) = nullptr;

    ~Impl()
    {
        if (extractor) destroy(extractor);
        if (module) FreeLibrary(module);
    }

    bool bind() noexcept
    {
        return bind_symbol(module, version, "SherpaOnnxGetVersionStr") &&
            bind_symbol(module, create, "SherpaOnnxCreateSpeakerEmbeddingExtractor") &&
            bind_symbol(module, destroy, "SherpaOnnxDestroySpeakerEmbeddingExtractor") &&
            bind_symbol(module, dimension, "SherpaOnnxSpeakerEmbeddingExtractorDim") &&
            bind_symbol(module, create_stream, "SherpaOnnxSpeakerEmbeddingExtractorCreateStream") &&
            bind_symbol(module, destroy_stream, "SherpaOnnxDestroyOnlineStream") &&
            bind_symbol(module, accept, "SherpaOnnxOnlineStreamAcceptWaveform") &&
            bind_symbol(module, finish, "SherpaOnnxOnlineStreamInputFinished") &&
            bind_symbol(module, is_ready, "SherpaOnnxSpeakerEmbeddingExtractorIsReady") &&
            bind_symbol(module, compute, "SherpaOnnxSpeakerEmbeddingExtractorComputeEmbedding") &&
            bind_symbol(module, destroy_embedding, "SherpaOnnxSpeakerEmbeddingExtractorDestroyEmbedding");
    }
};

SpeakerEmbedding::SpeakerEmbedding() = default;
SpeakerEmbedding::~SpeakerEmbedding() = default;

bool SpeakerEmbedding::open(const std::filesystem::path &runtime_dll,
                            const std::filesystem::path &model, std::string *error)
{
    close();
    try
    {
        if (runtime_dll.empty() || model.empty()) return fail(error, "Speaker runtime or model is not configured.");
        std::error_code code;
        const auto runtime = std::filesystem::absolute(runtime_dll, code);
        if (code || !std::filesystem::is_regular_file(runtime, code) ||
            !std::filesystem::is_regular_file(runtime.parent_path() / L"onnxruntime.dll", code))
            return fail(error, "Speaker runtime or its ONNX dependency is missing.");
        const auto model_path = std::filesystem::absolute(model, code);
        if (code || !std::filesystem::is_regular_file(model_path, code))
            return fail(error, "Speaker model file is missing.");

        // Keep the file stable between checksum verification and model loading.
        const HANDLE file = CreateFileW(model_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return fail(error, "Cannot open the speaker model file.");
        const std::unique_ptr<void, decltype(&CloseHandle)> model_lock(file, CloseHandle);

        auto next = std::make_unique<Impl>();
        next->model_id = model_digest(model_lock.get());
        if (std::find(std::begin(kSupportedModels), std::end(kSupportedModels), next->model_id) ==
            std::end(kSupportedModels))
            return fail(error, "Speaker model checksum does not match a supported CAM++ checkpoint.");

        next->module = LoadLibraryExW(runtime.c_str(), nullptr,
                                      LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!next->module || !next->bind()) return fail(error, "Cannot load the speaker runtime.");
        const char *version = next->version();
        if (!version || std::string_view(version) != kRuntimeVersion)
            return fail(error, "Speaker runtime version must be 2.0.2.");

        // The Windows sherpa-onnx loader converts UTF-8 model paths to UTF-16.
        const auto utf8 = model_path.u8string();
        const SherpaExtractorConfig config{reinterpret_cast<const char *>(utf8.c_str()), 1, 0, "cpu"};
        next->extractor = next->create(&config);
        if (!next->extractor || next->dimension(next->extractor) != static_cast<std::int32_t>(kSpeakerEmbeddingDimensions))
            return fail(error, "Speaker model did not initialize with the expected embedding size.");

        impl_ = std::move(next);
        std::vector<float> tone(kSpeakerMinimumFrames);
        for (std::size_t i = 0; i < tone.size(); ++i)
            tone[i] = 0.01f * std::sin(static_cast<float>(i % 80) * 0.078539816f);
        std::vector<float> warmup;
        if (!run(tone, warmup, error))
        {
            close();
            return false;
        }
        return true;
    }
    catch (const std::exception &)
    {
        close();
        return fail(error, "Could not initialize the speaker model.");
    }
}

bool SpeakerEmbedding::ready() const noexcept { return impl_ != nullptr; }

std::string_view SpeakerEmbedding::model_id() const noexcept
{
    return impl_ ? std::string_view(impl_->model_id) : std::string_view{};
}

bool SpeakerEmbedding::run(std::span<const float> mono16k, std::vector<float> &normalized,
                           std::string *error)
{
    normalized.clear();
    if (!impl_) return fail(error, "Speaker model is not ready.");
    if (mono16k.size() < kSpeakerMinimumFrames || mono16k.size() > kSpeakerMaximumFrames)
        return fail(error, "Speaker clip length is out of range.");
    if (!std::all_of(mono16k.begin(), mono16k.end(), [](float sample) {
        return std::isfinite(sample) && std::abs(sample) <= 1.0f;
    })) return fail(error, "Speaker clip contains invalid PCM samples.");

    try
    {
        const auto &state = *impl_;
        const std::unique_ptr<const SherpaStream, decltype(state.destroy_stream)> stream(
            state.create_stream(state.extractor), state.destroy_stream);
        if (!stream) return fail(error, "Could not start the speaker audio stream.");
        state.accept(stream.get(), kSpeakerSampleRate, mono16k.data(), static_cast<std::int32_t>(mono16k.size()));
        state.finish(stream.get());
        if (!state.is_ready(state.extractor, stream.get())) return fail(error, "Speaker clip has too little audio.");

        const std::unique_ptr<const float, decltype(state.destroy_embedding)> embedding(
            state.compute(state.extractor, stream.get()), state.destroy_embedding);
        if (!embedding) return fail(error, "Could not extract a speaker embedding.");
        const std::span<const float, kSpeakerEmbeddingDimensions> vector(embedding.get(), kSpeakerEmbeddingDimensions);
        double squared_norm = 0.0;
        for (const float value : vector) squared_norm += static_cast<double>(value) * value;
        if (!std::isfinite(squared_norm) || squared_norm <= 0.0)
            return fail(error, "Speaker embedding could not be normalized.");
        const double norm = std::sqrt(squared_norm);
        normalized.resize(kSpeakerEmbeddingDimensions);
        std::transform(vector.begin(), vector.end(), normalized.begin(), [norm](float value) {
            return static_cast<float>(value / norm);
        });
        if (error) error->clear();
        return true;
    }
    catch (const std::exception &)
    {
        normalized.clear();
        return fail(error, "Speaker embedding inference failed.");
    }
}

void SpeakerEmbedding::close() noexcept { impl_.reset(); }
}

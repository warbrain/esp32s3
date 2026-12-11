#pragma once

#include "engine/framework/modules/transformers/qwen35_decoder_runtime.h"

#include <filesystem>
#include <functional>

namespace engine::modules {

struct Qwen35GgufWeights {
    Qwen35DecoderConfig config;
    std::shared_ptr<const assets::TensorSource> source;
    int64_t trained_context = 0;
};

// Exposes GGUF weights to the native decoder in its normal logical layout.
Qwen35GgufWeights load_qwen35_gguf_weights(
    const std::filesystem::path & path,
    std::function<bool()> is_current = {});

}  // namespace engine::modules

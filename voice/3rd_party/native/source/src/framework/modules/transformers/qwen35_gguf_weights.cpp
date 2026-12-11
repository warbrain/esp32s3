#include "engine/framework/modules/transformers/qwen35_gguf_weights.h"

#include "engine/framework/assets/gguf_metadata.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <numeric>
#include <stdexcept>
#include <utility>

namespace engine::modules {
namespace {

using assets::RawTensorData;
using assets::TensorMetadata;
using assets::TensorSource;
using assets::TensorStorageType;

enum class Layout { Unchanged, ConvKernel, RmsScale, DecayScale };

class Qwen35TensorSource final : public TensorSource {
public:
    Qwen35TensorSource(std::shared_ptr<const TensorSource> source,
        const Qwen35DecoderConfig & config, std::function<bool()> is_current)
        : source_(std::move(source)), is_current_(std::move(is_current)) {
        const auto hidden = config.hidden_size;
        const auto heads = config.heads * config.head_dim;
        const auto kv = config.kv_heads * config.head_dim;
        const auto keys = config.linear_key_head_dim * config.linear_num_key_heads;
        const auto values = config.linear_value_head_dim * config.linear_num_value_heads;
        const auto channels = 2 * keys + values;
        const auto ffn = config.intermediate_size;
        const auto & root = config.weight_prefix;
        add(root + ".embed_tokens.weight", "token_embd.weight", {config.vocab_size, hidden});
        add(root + ".norm.weight", "output_norm.weight", {hidden}, Layout::RmsScale);
        if (!config.tie_word_embeddings) {
            add(config.lm_head_prefix + ".weight", "output.weight", {config.vocab_size, hidden});
        }

        for (int64_t index = 0; index < config.layers; ++index) {
            check_current();
            const auto layer = root + ".layers." + std::to_string(index);
            const auto block = "blk." + std::to_string(index) + ".";
            add(layer + ".input_layernorm.weight", block + "attn_norm.weight", {hidden}, Layout::RmsScale);
            add(layer + ".post_attention_layernorm.weight", block + "post_attention_norm.weight",
                {hidden}, Layout::RmsScale);
            add(layer + ".mlp.gate_proj.weight", block + "ffn_gate.weight", {ffn, hidden});
            add(layer + ".mlp.up_proj.weight", block + "ffn_up.weight", {ffn, hidden});
            add(layer + ".mlp.down_proj.weight", block + "ffn_down.weight", {hidden, ffn});

            if ((index + 1) % config.full_attention_interval == 0) {
                const auto attention = layer + ".self_attn.";
                add(attention + "q_proj.weight", block + "attn_q.weight", {2 * heads, hidden});
                add(attention + "k_proj.weight", block + "attn_k.weight", {kv, hidden});
                add(attention + "v_proj.weight", block + "attn_v.weight", {kv, hidden});
                add(attention + "o_proj.weight", block + "attn_output.weight", {hidden, heads});
                add(attention + "q_norm.weight", block + "attn_q_norm.weight", {config.head_dim}, Layout::RmsScale);
                add(attention + "k_norm.weight", block + "attn_k_norm.weight", {config.head_dim}, Layout::RmsScale);
            } else {
                const auto attention = layer + ".linear_attn.";
                const auto value_heads = config.linear_num_value_heads;
                add(attention + "in_proj_qkv.weight", block + "attn_qkv.weight", {channels, hidden});
                add(attention + "in_proj_z.weight", block + "attn_gate.weight", {values, hidden});
                add(attention + "in_proj_a.weight", block + "ssm_alpha.weight", {value_heads, hidden});
                add(attention + "in_proj_b.weight", block + "ssm_beta.weight", {value_heads, hidden});
                add(attention + "conv1d.weight", block + "ssm_conv1d.weight",
                    {channels, config.linear_conv_kernel_dim}, Layout::ConvKernel);
                add(attention + "dt_bias", block + "ssm_dt.bias", {value_heads});
                add(attention + "A_log", block + "ssm_a", {value_heads}, Layout::DecayScale);
                add(attention + "norm.weight", block + "ssm_norm.weight", {config.linear_value_head_dim});
                add(attention + "out_proj.weight", block + "ssm_out.weight", {hidden, values});
            }
        }
    }

    const std::filesystem::path & source_path() const noexcept override { return source_->source_path(); }

    bool has_tensor(std::string_view name) const noexcept override { return routes_.find(name) != routes_.end(); }

    TensorMetadata require_metadata(std::string_view name) const override { return require_route(name).logical; }

    std::vector<TensorMetadata> tensors() const override {
        std::vector<TensorMetadata> out;
        out.reserve(routes_.size());
        for (const auto & [name, route] : routes_) {
            (void)name;
            out.push_back(route.logical);
        }
        return out;
    }

    void release_storage() const override { source_->release_storage(); }

    RawTensorData require_tensor_data(std::string_view name) const override {
        check_current();
        const auto & route = require_route(name);
        if (route.layout == Layout::RmsScale || route.layout == Layout::DecayScale) {
            const auto values = read_f32(route);
            RawTensorData out{route.logical, std::vector<std::byte>(values.size() * sizeof(float))};
            std::memcpy(out.bytes.data(), values.data(), out.bytes.size());
            return out;
        }
        auto out = source_->require_tensor_data(route.physical.name);
        out.metadata = route.logical;
        return out;
    }

    std::vector<float> require_f32(std::string_view name,
        const std::optional<std::vector<int64_t>> & expected_shape) const override {
        check_current();
        const auto & route = require_route(name);
        if (expected_shape && *expected_shape != route.logical.shape) {
            throw std::runtime_error("Qwen GGUF tensor shape mismatch: " + std::string(name));
        }
        return read_f32(route);
    }

    std::optional<std::vector<float>> optional_f32(std::string_view name,
        const std::optional<std::vector<int64_t>> & expected_shape) const override {
        if (!has_tensor(name)) return std::nullopt;
        return require_f32(name, expected_shape);
    }

    void set_backend_tensor(ggml_tensor * tensor, std::string_view name, TensorStorageType type,
        const std::vector<int64_t> & expected_shape) const override {
        check_current();
        const auto & route = require_route(name);
        if (route.layout == Layout::Unchanged) {
            // Upload native quantized weights from the mapped GGUF without a
            // staging copy or dequantizing and requantizing the matrices.
            source_->set_backend_tensor(tensor, route.physical.name, type, expected_shape);
        } else {
            TensorSource::set_backend_tensor(tensor, name, type, expected_shape);
        }
    }

    void set_backend_f32_tensor(ggml_tensor * tensor, std::string_view name,
        const std::vector<int64_t> & expected_shape) const override {
        set_backend_tensor(tensor, name, TensorStorageType::F32, expected_shape);
    }

    int64_t require_i64_scalar(std::string_view name) const override {
        check_current();
        return source_->require_i64_scalar(require_route(name).physical.name);
    }

private:
    struct Route {
        TensorMetadata physical;
        TensorMetadata logical;
        Layout layout;
    };

    void check_current() const {
        if (is_current_ && !is_current_()) throw std::runtime_error("Qwen GGUF model loading cancelled");
    }

    void add(std::string alias, const std::string & name, const std::vector<int64_t> & shape,
        Layout layout = Layout::Unchanged) {
        auto physical = source_->require_metadata(name);
        if (physical.shape != shape) throw std::runtime_error("Qwen GGUF tensor shape mismatch: " + name);
        TensorMetadata logical{std::move(alias), physical.dtype, shape};
        if (layout == Layout::ConvKernel) {
            // [channels, taps] and [channels, 1, taps] have the same byte order.
            logical.shape.insert(logical.shape.begin() + 1, 1);
        }
        if (layout == Layout::RmsScale || layout == Layout::DecayScale) logical.dtype = "F32";
        auto key = logical.name;
        routes_.emplace(std::move(key), Route{std::move(physical), std::move(logical), layout});
    }

    const Route & require_route(std::string_view name) const {
        const auto route = routes_.find(name);
        if (route == routes_.end()) throw std::runtime_error("missing Qwen GGUF tensor: " + std::string(name));
        return route->second;
    }

    std::vector<float> read_f32(const Route & route) const {
        auto values = source_->require_f32(route.physical.name, route.physical.shape);
        if (route.layout == Layout::RmsScale) {
            // Gemma-style RMS normalization adds 1 to its weight at runtime.
            for (auto & value : values) value -= 1.0F;
        } else if (route.layout == Layout::DecayScale) {
            // GGUF stores the already exponentiated negative decay.
            for (auto & value : values) {
                if (!std::isfinite(value) || value >= 0.0F) {
                    throw std::runtime_error("invalid Qwen GGUF recurrence decay: " + route.physical.name);
                }
                value = std::log(-value);
            }
        }
        return values;
    }

    std::shared_ptr<const TensorSource> source_;
    std::function<bool()> is_current_;
    std::map<std::string, Route, std::less<>> routes_;
};

Qwen35DecoderConfig read_config(const assets::GgufMetadata & metadata, const TensorSource & source) {
    Qwen35DecoderConfig config;
    const auto count = metadata.require_int("qwen35.block_count", 1, 256);
    const auto nextn = metadata.has("qwen35.nextn_predict_layers")
        ? metadata.require_int("qwen35.nextn_predict_layers", 0, count - 1)
        : 0;
    // The optional next-token prediction blocks are for speculative decoding.
    config.layers = count - nextn;
    config.hidden_size = metadata.require_int("qwen35.embedding_length", 1, 32768);
    config.intermediate_size = metadata.require_int("qwen35.feed_forward_length", 1, 262144);
    config.heads = metadata.require_int("qwen35.attention.head_count", 1, 256);
    config.kv_heads = metadata.require_int("qwen35.attention.head_count_kv", 1, config.heads);
    config.head_dim = metadata.require_int("qwen35.attention.key_length", 2, 4096);
    if (config.heads % config.kv_heads != 0 ||
        metadata.require_int("qwen35.attention.value_length") != config.head_dim) {
        throw std::runtime_error("unsupported Qwen GGUF full attention dimensions");
    }
    config.full_attention_interval = metadata.require_int("qwen35.full_attention_interval", 1, config.layers);
    config.linear_conv_kernel_dim = metadata.require_int("qwen35.ssm.conv_kernel", 2, 64);
    config.linear_key_head_dim = metadata.require_int("qwen35.ssm.state_size", 1, 4096);
    config.linear_num_key_heads = metadata.require_int("qwen35.ssm.group_count", 1, 256);
    config.linear_num_value_heads = metadata.require_int("qwen35.ssm.time_step_rank", 1, 256);
    const auto inner = metadata.require_int("qwen35.ssm.inner_size", 1, 262144);
    config.linear_value_head_dim = inner / config.linear_num_value_heads;
    if (inner % config.linear_num_value_heads != 0 ||
        config.linear_num_value_heads % config.linear_num_key_heads != 0 ||
        config.linear_value_head_dim != config.linear_key_head_dim) {
        throw std::runtime_error("unsupported Qwen GGUF linear attention dimensions");
    }
    config.gguf_linear_attention = true;
    config.rms_norm_eps = metadata.require_f32("qwen35.attention.layer_norm_rms_epsilon");
    config.rope_theta = metadata.require_f32("qwen35.rope.freq_base");
    const auto rotary_dim = metadata.require_int("qwen35.rope.dimension_count", 2, config.head_dim);
    const auto sections = metadata.require_int_array("qwen35.rope.dimension_sections");
    if (config.rms_norm_eps <= 0.0F || config.rope_theta <= 0.0F || rotary_dim % 2 != 0 ||
        (sections.size() != 3 && sections.size() != 4) || (sections.size() == 4 && sections[3] != 0) ||
        std::any_of(sections.begin(), sections.end(), [](int64_t v) { return v < 0; }) ||
        std::accumulate(sections.begin(), sections.end(), int64_t{0}) != rotary_dim / 2 ||
        metadata.find_string("qwen35.rope.scaling.type").value_or("none") != "none") {
        throw std::runtime_error("unsupported Qwen GGUF rotary or normalization configuration");
    }
    // Text positions are identical across the three MRoPE axes.
    config.partial_rotary_factor = static_cast<float>(rotary_dim) / static_cast<float>(config.head_dim);

    const auto embedding = source.require_metadata("token_embd.weight");
    if (embedding.shape.size() != 2 || embedding.shape[0] <= 0 ||
        embedding.shape[0] > 1048576 || embedding.shape[1] != config.hidden_size) {
        throw std::runtime_error("invalid Qwen GGUF token embedding dimensions");
    }
    config.vocab_size = embedding.shape[0];
    config.tie_word_embeddings = !source.has_tensor("output.weight");
    config.weight_prefix = "model";
    config.lm_head_prefix = "lm_head";
    return config;
}

}  // namespace

Qwen35GgufWeights load_qwen35_gguf_weights(
    const std::filesystem::path & path, std::function<bool()> is_current) {
    if (is_current && !is_current()) throw std::runtime_error("Qwen GGUF model loading cancelled");
    const assets::GgufMetadata metadata(path);
    if (metadata.require_string("general.architecture") != "qwen35") {
        throw std::runtime_error("local chat requires a Qwen qwen35 GGUF model");
    }
    auto physical = assets::open_tensor_source(path);
    Qwen35GgufWeights result;
    result.config = read_config(metadata, *physical);
    result.trained_context = metadata.require_int("qwen35.context_length", 1, 16777216);
    result.source = std::make_shared<Qwen35TensorSource>(std::move(physical), result.config, std::move(is_current));
    return result;
}

}  // namespace engine::modules

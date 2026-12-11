#include "audiocpp_chat.h"

#include "engine/framework/modules/transformers/qwen35_decoder_runtime.h"
#include "engine/framework/modules/transformers/qwen35_gguf_weights.h"
#include "engine/framework/sampling/hf_sampler.h"
#include "engine/framework/tokenizers/llama_bpe.h"

#include "gguf.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

namespace engine_assets = engine::assets;
namespace engine_core = engine::core;
namespace engine_modules = engine::modules;
namespace engine_tokenizers = engine::tokenizers;

using Clock = std::chrono::steady_clock;
using Tokenizer = engine_tokenizers::LlamaBpeTokenizer;

constexpr int64_t cache_steps = 512;
constexpr int generation_limit = 192;
constexpr size_t max_message_count = 32;
constexpr size_t max_message_bytes = 32 * 1024;
constexpr size_t graph_bytes = 128ull * 1024ull * 1024ull;
constexpr size_t weight_metadata_bytes = 8ull * 1024ull * 1024ull;
constexpr std::string_view chat_start = "<|im_start|>";
constexpr std::string_view chat_end = "<|im_end|>";
constexpr std::string_view think_open = "<think>";
constexpr std::string_view think_close = "</think>";
constexpr std::string_view think_disabled = "<think>\n\n</think>\n\n";

double elapsed_ms(Clock::time_point start) {
    return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

void set_error(char * error, size_t capacity, std::string_view message) noexcept {
    if (error == nullptr || capacity == 0) {
        return;
    }
    const size_t copied = std::min(capacity - 1, message.size());
    if (copied != 0) {
        std::memcpy(error, message.data(), copied);
    }
    error[copied] = '\0';
}

struct Progress {
    audiocpp_chat_callback_t callback;
    void * user;
    mutable std::atomic<bool> cancelled{false};

    bool send(const char * text, size_t bytes) const noexcept {
        if (cancelled.load(std::memory_order_relaxed)) {
            return false;
        }
        if (callback != nullptr) {
            try {
                if (callback(text, bytes, user) != 0) {
                    return true;
                }
            } catch (...) {
                // A callback must not unwind through a backend worker.
            }
            cancelled.store(true, std::memory_order_relaxed);
            return false;
        }
        return true;
    }

    bool current() const noexcept { return send(nullptr, 0); }
};

class CpuAbortScope {
public:
    CpuAbortScope(ggml_backend_t backend, Progress & progress) : backend_(backend) {
        const auto device = ggml_backend_get_device(backend_);
        const auto registry = device != nullptr ? ggml_backend_dev_backend_reg(device) : nullptr;
        if (registry != nullptr) {
            setter_ = reinterpret_cast<ggml_backend_set_abort_callback_t>(
                ggml_backend_reg_get_proc_address(registry, "ggml_backend_set_abort_callback"));
        }
        if (setter_ != nullptr) {
            setter_(backend_, [](void * user) {
                return !static_cast<const Progress *>(user)->current();
            }, &progress);
        }
    }

    ~CpuAbortScope() {
        if (setter_ != nullptr) {
            setter_(backend_, nullptr, nullptr);
        }
    }
    CpuAbortScope(const CpuAbortScope &) = delete;
    CpuAbortScope & operator=(const CpuAbortScope &) = delete;

private:
    ggml_backend_t backend_;
    ggml_backend_set_abort_callback_t setter_ = nullptr;
};

std::string_view trim(std::string_view text) {
    constexpr std::string_view space = " \t\r\n";
    const auto first = text.find_first_not_of(space);
    if (first == std::string_view::npos) {
        return {};
    }
    return text.substr(first, text.find_last_not_of(space) - first + 1);
}

// The vocabulary can emit the bytes of one code point in different tokens.
// Hold back incomplete UTF-8 at the end until the next token arrives.
size_t utf8_prefix(std::string_view text) {
    size_t pos = 0;
    while (pos < text.size()) {
        const auto lead = static_cast<unsigned char>(text[pos]);
        if (lead < 0x80) {
            ++pos;
            continue;
        }
        const size_t width = lead >= 0xc2 && lead <= 0xdf ? 2 :
                             lead >= 0xe0 && lead <= 0xef ? 3 :
                             lead >= 0xf0 && lead <= 0xf4 ? 4 : 0;
        if (width == 0 || width > text.size() - pos) {
            break;
        }
        const auto second = static_cast<unsigned char>(text[pos + 1]);
        if ((lead == 0xe0 && second < 0xa0) || (lead == 0xed && second > 0x9f) ||
            (lead == 0xf0 && second < 0x90) || (lead == 0xf4 && second > 0x8f)) {
            break;
        }
        size_t i = 1;
        while (i < width && (static_cast<unsigned char>(text[pos + i]) & 0xc0) == 0x80) {
            ++i;
        }
        if (i != width) {
            break;
        }
        pos += width;
    }
    return pos;
}

std::unique_ptr<gguf_context, decltype(&gguf_free)> open_vocab(const std::filesystem::path & path) {
    std::FILE * input = nullptr;
#ifdef _WIN32
    _wfopen_s(&input, path.c_str(), L"rb");
#else
    input = std::fopen(path.c_str(), "rb");
#endif
    const std::unique_ptr<std::FILE, decltype(&std::fclose)> file(input, &std::fclose);
    if (file == nullptr) {
        throw std::runtime_error("Cannot open Qwen35 GGUF tokenizer metadata");
    }
    std::unique_ptr<gguf_context, decltype(&gguf_free)> vocab(
        gguf_init_from_file_ptr(file.get(), {true, nullptr}), &gguf_free);
    if (vocab == nullptr) {
        throw std::runtime_error("Invalid Qwen35 GGUF tokenizer metadata");
    }
    return vocab;
}

int64_t key(const gguf_context & vocab, const char * name, gguf_type expected) {
    const int64_t id = gguf_find_key(&vocab, name);
    if (id < 0 || gguf_get_kv_type(&vocab, id) != expected) {
        throw std::runtime_error(std::string("Invalid Qwen35 GGUF tokenizer key: ") + name);
    }
    return id;
}

std::vector<std::string> string_array(const gguf_context & vocab, const char * name) {
    const int64_t id = key(vocab, name, GGUF_TYPE_ARRAY);
    const size_t count = gguf_get_arr_n(&vocab, id);
    if (gguf_get_arr_type(&vocab, id) != GGUF_TYPE_STRING || count == 0 || count > 1000000) {
        throw std::runtime_error(std::string("Invalid Qwen35 GGUF tokenizer array: ") + name);
    }
    std::vector<std::string> values;
    values.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        values.emplace_back(gguf_get_arr_str(&vocab, id, i));
    }
    return values;
}

struct ChatTokenizer {
    std::unique_ptr<Tokenizer> tokenizer;
    size_t size = 0;
    int32_t eos = -1;
    int32_t im_end = -1;
    int32_t end_of_text = -1;
    std::vector<int32_t> masked_tokens;
};

ChatTokenizer load_tokenizer(const std::filesystem::path & path, int64_t vocab_size) {
    const auto vocab = open_vocab(path);
    const auto name = [&](const char * label) {
        return std::string_view(gguf_get_val_str(vocab.get(), key(*vocab, label, GGUF_TYPE_STRING)));
    };
    if (name("tokenizer.ggml.model") != "gpt2" || name("tokenizer.ggml.pre") != "qwen35") {
        throw std::runtime_error("Unsupported Qwen35 GGUF tokenizer");
    }
    engine_tokenizers::LlamaBpeTokenizerSpec spec;
    spec.pre_type = engine_tokenizers::LlamaBpePreTokenizer::Qwen35;
    auto & words = spec.gguf_vocabulary.emplace();
    words.tokens = string_array(*vocab, "tokenizer.ggml.tokens");
    words.merges = string_array(*vocab, "tokenizer.ggml.merges");
    const size_t token_count = words.tokens.size();
    const auto types = key(*vocab, "tokenizer.ggml.token_type", GGUF_TYPE_ARRAY);
    if (vocab_size != static_cast<int64_t>(token_count) || gguf_get_arr_n(vocab.get(), types) != token_count ||
        gguf_get_arr_type(vocab.get(), types) != GGUF_TYPE_INT32) {
        throw std::runtime_error("Qwen35 model and tokenizer vocabulary sizes differ");
    }
    const auto * entries = static_cast<const int32_t *>(gguf_get_arr_data(vocab.get(), types));
    words.token_types.assign(entries, entries + token_count);

    ChatTokenizer result;
    result.size = token_count;
    const auto eos = gguf_get_val_u32(vocab.get(), key(*vocab, "tokenizer.ggml.eos_token_id", GGUF_TYPE_UINT32));
    if (eos >= token_count) {
        throw std::runtime_error("Qwen35 EOS token is outside the model vocabulary");
    }
    result.eos = static_cast<int32_t>(eos);
    result.tokenizer = std::make_unique<Tokenizer>(std::move(spec));
    const auto & tokenizer = *result.tokenizer;
    const auto im_start = tokenizer.find_token_id(std::string(chat_start));
    const auto im_end = tokenizer.find_token_id(std::string(chat_end));
    if (!im_start || !im_end || !tokenizer.is_control_token_id(*im_start) || !tokenizer.is_control_token_id(*im_end)) {
        throw std::runtime_error("Qwen35 tokenizer is missing chat tokens");
    }
    result.im_end = *im_end;
    result.end_of_text = tokenizer.find_token_id("<|endoftext|>").value_or(-1);
    const auto think_start_id = tokenizer.find_token_id(std::string(think_open)).value_or(-1);
    const auto think_end_id = tokenizer.find_token_id(std::string(think_close)).value_or(-1);
    for (int32_t id = 0; id < static_cast<int32_t>(token_count); ++id) {
        if (id == result.eos || id == result.im_end || id == result.end_of_text) {
            continue;
        }
        if (id == think_start_id || id == think_end_id || !tokenizer.contains_token_id(id) || tokenizer.is_special_token_id(id)) {
            result.masked_tokens.push_back(id);
        }
    }
    return result;
}

void append_tokens(std::vector<int32_t> & target, const Tokenizer & tokenizer, std::string_view text, bool special) {
    const auto tokens = tokenizer.encode(std::string(text), special);
    target.insert(target.end(), tokens.begin(), tokens.end());
}

std::vector<int32_t> prompt_tokens(const Tokenizer & tokenizer, const audiocpp_chat_message_t * messages,
                                   size_t count, size_t budget) {
    std::vector<std::vector<int32_t>> turns(count);
    for (size_t i = 0; i < count; ++i) {
        if (messages[i].role == nullptr || messages[i].content == nullptr) {
            throw std::invalid_argument("Qwen35 chat message is missing a role or text");
        }
        const std::string_view role(messages[i].role);
        const auto text = trim(messages[i].content);
        if (text.empty() || text.size() > max_message_bytes || utf8_prefix(text) != text.size() ||
            (role != "user" && role != "assistant" && !(role == "system" && i == 0)) ||
            (i == count - 1 && role != "user")) {
            throw std::invalid_argument("Invalid Qwen35 chat turn");
        }
        std::string header(chat_start);
        header.append(role).push_back('\n');
        if (role == "assistant") {
            header.append(think_disabled);
        }
        auto & turn = turns[i];
        append_tokens(turn, tokenizer, header, true);
        append_tokens(turn, tokenizer, text, false);
        append_tokens(turn, tokenizer, "<|im_end|>\n", true);
    }

    std::vector<int32_t> prompt;
    const bool system = std::string_view(messages[0].role) == "system";
    if (system) {
        prompt = std::move(turns[0]);
    }
    auto suffix = tokenizer.encode("<|im_start|>assistant\n<think>\n\n</think>\n\n", true);
    size_t total = prompt.size() + suffix.size() + turns.back().size();
    if (total > budget) {
        throw std::invalid_argument("Qwen35 chat prompt exceeds its bounded context");
    }
    // Retain only complete user/assistant pairs from the most recent history.
    size_t first = count - 1;
    while (first >= (system ? 3u : 2u) && std::string_view(messages[first - 2].role) == "user" &&
           std::string_view(messages[first - 1].role) == "assistant") {
        const size_t pair_size = turns[first - 2].size() + turns[first - 1].size();
        if (pair_size > budget - total) {
            break;
        }
        total += pair_size;
        first -= 2;
    }
    prompt.reserve(total);
    for (size_t i = first; i < count; ++i) {
        prompt.insert(prompt.end(), turns[i].begin(), turns[i].end());
    }
    prompt.insert(prompt.end(), suffix.begin(), suffix.end());
    return prompt;
}

}  // namespace

struct audiocpp_chat {
    engine_core::ExecutionContext execution;
    ChatTokenizer vocabulary;
    std::unique_ptr<engine_modules::Qwen35DecoderRuntime> decoder;
    std::mutex mutex;
    int64_t context = 0;
    size_t hidden_size = 0;

    audiocpp_chat(const std::filesystem::path & path, int threads, const Progress & progress)
        : execution(engine_core::BackendConfig{engine_core::BackendType::Cpu, 0, threads}) {
        auto weights = engine_modules::load_qwen35_gguf_weights(path, [&] { return progress.current(); });
        vocabulary = load_tokenizer(path, weights.config.vocab_size);
        if (!progress.current()) {
            throw std::runtime_error("Qwen35 model loading was cancelled");
        }
        context = std::min(cache_steps, weights.trained_context);
        if (context <= generation_limit) {
            throw std::runtime_error("Qwen35 model context is too small for a chat session");
        }
        hidden_size = static_cast<size_t>(weights.config.hidden_size);
        weights.config.decode_cache_steps = context;
        weights.config.lazy_decode_cache = true;
        decoder = std::make_unique<engine_modules::Qwen35DecoderRuntime>(
            std::move(weights.source), std::move(weights.config), execution,
            graph_bytes, weight_metadata_bytes, engine_assets::TensorStorageType::Native);
    }

    int generate(const audiocpp_chat_message_t * messages, size_t count,
                 int max_tokens, Progress & progress, audiocpp_chat_metrics_t & metrics) {
        if (messages == nullptr || count == 0 || count > max_message_count || max_tokens < 1 || max_tokens > generation_limit) {
            throw std::invalid_argument("Invalid Qwen35 chat message count or output limit");
        }
        std::unique_lock lock(mutex, std::try_to_lock);
        if (!lock.owns_lock()) {
            throw std::runtime_error("Qwen35 chat session is busy");
        }
        if (!progress.current()) {
            return 1;
        }
        CpuAbortScope abort(execution.backend(), progress);
        const auto started = Clock::now();
        const auto prompt = prompt_tokens(*vocabulary.tokenizer, messages, count, static_cast<size_t>(context - max_tokens));
        metrics.prompt_tokens = prompt.size();
        if (!progress.current()) {
            return 1;
        }
        auto session = decoder->create_decode_session(static_cast<int64_t>(prompt.size()) + max_tokens);
        const auto prefill_started = Clock::now();
        auto initial = session->prefill_embeddings(decoder->token_embedding(prompt), static_cast<int64_t>(prompt.size()));
        std::vector<float> hidden(initial.hidden.end() - static_cast<std::ptrdiff_t>(hidden_size), initial.hidden.end());
        metrics.prefill_ms = elapsed_ms(prefill_started);

        const auto decode_started = Clock::now();
        std::vector<int32_t> generated;
        generated.reserve(static_cast<size_t>(max_tokens));
        size_t published = 0;
        for (int iteration = 0; iteration < max_tokens; ++iteration) {
            if (!progress.current()) {
                return 1;
            }
            auto logits = decoder->lm_head(hidden);
            if (logits.size() != vocabulary.size) {
                throw std::runtime_error("Qwen35 decoder logits do not match its vocabulary");
            }
            for (const auto id : vocabulary.masked_tokens) {
                logits[static_cast<size_t>(id)] = -std::numeric_limits<float>::infinity();
            }
            const auto token = engine::sampling::HfLogitsProcessor::argmax(logits.data(), logits.size(), "Qwen35 chat");
            if (!std::isfinite(logits[static_cast<size_t>(token)])) {
                throw std::runtime_error("Qwen35 decoder produced no valid next token");
            }
            if (token == vocabulary.eos || token == vocabulary.im_end || token == vocabulary.end_of_text) {
                break;
            }
            generated.push_back(token);
            metrics.generated_tokens = generated.size();
            const auto text = vocabulary.tokenizer->decode(generated, true);
            const size_t available = utf8_prefix(text);
            if (available > published) {
                if (published == 0) {
                    metrics.first_token_ms = elapsed_ms(started);
                }
                if (!progress.send(text.data(), available)) {
                    return 1;
                }
                published = available;
            }
            if (iteration + 1 < max_tokens) {
                hidden = session->run_embedding_step(decoder->token_embedding({token}));
            }
        }
        metrics.decode_ms = elapsed_ms(decode_started);
        if (published == 0) {
            throw std::runtime_error("Qwen35 returned no visible reply");
        }
        return progress.current() ? 0 : 1;
    }
};

audiocpp_chat_t * audiocpp_chat_create(const char * model_path_utf8, int threads, audiocpp_chat_callback_t callback,
                                       void * user, char * error, size_t error_size) {
    set_error(error, error_size, {});
    const Progress progress{callback, user};
    try {
        if (model_path_utf8 == nullptr || *model_path_utf8 == '\0' || threads < 1 || threads > 256) {
            throw std::invalid_argument("Qwen35 model path or CPU thread count is invalid");
        }
        if (!progress.current()) {
            throw std::runtime_error("Qwen35 model loading was cancelled");
        }
        auto chat = std::make_unique<audiocpp_chat>(std::filesystem::u8path(model_path_utf8), threads, progress);
        if (!progress.current()) {
            throw std::runtime_error("Qwen35 model loading was cancelled");
        }
        return chat.release();
    } catch (const std::exception & e) {
        set_error(error, error_size, e.what());
    } catch (...) {
        set_error(error, error_size, "Unexpected Qwen35 model load failure");
    }
    return nullptr;
}

int audiocpp_chat_generate(audiocpp_chat_t * chat, const audiocpp_chat_message_t * messages, size_t message_count,
                           int max_tokens, audiocpp_chat_callback_t callback, void * user,
                           audiocpp_chat_metrics_t * metrics, char * error, size_t error_size) {
    set_error(error, error_size, {});
    audiocpp_chat_metrics_t ignored{};
    auto & measured = metrics != nullptr ? *metrics : ignored;
    measured = {};
    Progress progress{callback, user};
    try {
        if (chat == nullptr) {
            throw std::invalid_argument("Missing Qwen35 chat session");
        }
        return chat->generate(messages, message_count, max_tokens, progress, measured);
    } catch (const std::exception & e) {
        if (progress.cancelled.load(std::memory_order_relaxed)) {
            return 1;
        }
        set_error(error, error_size, e.what());
    } catch (...) {
        if (progress.cancelled.load(std::memory_order_relaxed)) {
            return 1;
        }
        set_error(error, error_size, "Unexpected Qwen35 chat failure");
    }
    return -1;
}

void audiocpp_chat_destroy(audiocpp_chat_t * chat) {
    delete chat;
}

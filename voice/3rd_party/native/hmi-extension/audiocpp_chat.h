#pragma once

#include "audiocpp.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct audiocpp_chat audiocpp_chat_t;

typedef struct audiocpp_chat_message {
    const char * role;
    const char * content;
} audiocpp_chat_message_t;

/* A non-NULL value is the cumulative UTF-8 reply, valid only for the callback.
 * NULL and zero bytes poll for cancellation. Return zero to stop. The
 * cancellation poll may run from a compute thread and must be thread safe. */
typedef int (*audiocpp_chat_callback_t)(const char * utf8, size_t bytes, void * user);

typedef struct audiocpp_chat_metrics {
    size_t prompt_tokens;
    size_t generated_tokens;
    double prefill_ms;
    double first_token_ms;
    double decode_ms;
} audiocpp_chat_metrics_t;

/* Create a CPU session and validate/load the Qwen35 GGUF. Returns NULL on
 * cancellation or failure. Caller-provided errors are UTF-8, NUL-terminated
 * within the supplied capacity when both the buffer and capacity are present. */
AUDIOCPP_API audiocpp_chat_t * audiocpp_chat_create(
    const char * model_path_utf8, int threads, audiocpp_chat_callback_t callback,
    void * user, char * error, size_t error_size);

/* Accepts text system/user/assistant turns and emits the cumulative reply.
 * Returns 0 on completion, 1 on cancellation, and -1 on error. A handle owns
 * only model/compute state. The caller supplies the conversation on each call. */
AUDIOCPP_API int audiocpp_chat_generate(
    audiocpp_chat_t * chat, const audiocpp_chat_message_t * messages, size_t message_count,
    int max_tokens, audiocpp_chat_callback_t callback, void * user,
    audiocpp_chat_metrics_t * metrics, char * error, size_t error_size);

/* Destroy only after all calls using the handle have returned. */
AUDIOCPP_API void audiocpp_chat_destroy(audiocpp_chat_t * chat);

#ifdef __cplusplus
}
#endif

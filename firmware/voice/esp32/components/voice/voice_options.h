/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One retained text question. Oversized widgets are rejected, never truncated. */
#define VOICE_OPTIONS_MAX 8
#define VOICE_OPTION_BYTES 192
#define VOICE_OPTION_ID_BYTES 80
#define VOICE_OPTION_QUESTION_BYTES 384
typedef enum {
    VOICE_OPTIONS_EMPTY, VOICE_OPTIONS_READY, VOICE_OPTIONS_QUEUED,
    VOICE_OPTIONS_SENDING, VOICE_OPTIONS_SELECTED, VOICE_OPTIONS_UNCERTAIN,
    VOICE_OPTIONS_STALE,
} voice_options_status_t;

typedef struct {
    uint32_t generation, revision;
    char widget_id[VOICE_OPTION_ID_BYTES], message_id[VOICE_OPTION_ID_BYTES];
    char question[VOICE_OPTION_QUESTION_BYTES];
    char labels[VOICE_OPTIONS_MAX][VOICE_OPTION_BYTES];
    int count, selected;
    double state_version;
    voice_options_status_t status;
    bool saved;
    char detail[96];
} voice_options_t;

/* Snapshots and commands can cross tasks. No caller retains internal pointers. */
bool voice_options_snapshot(voice_options_t *out);
void voice_options_clear(void);
void voice_options_disconnected(void);
bool voice_options_publish(const voice_options_t *question);
bool voice_options_request(uint32_t generation, int index);
bool voice_options_pending(void);
bool voice_options_waiting(void);
bool voice_options_take(voice_options_t *out);
/* USB console: options, or options.select=GENERATION,INDEX (zero based). */
bool voice_options_console(const char *line);
void voice_options_result(uint32_t generation, voice_options_status_t status,
                         bool saved, const char *detail);

/* Session-task JSON adapter; not linked into Link-only or simulator builds. */
struct cJSON;
bool voice_options_receive(const struct cJSON *payload);
/* message_id: the row's id when the event carries it outside the payload (or NULL).
 * streamed_text must belong to this payload's message, never a previous reply. */
bool voice_options_receive_message(const struct cJSON *payload, const char *message_id,
                                  const char *streamed_text);
struct cJSON *voice_options_chat_body(const voice_options_t *q, const char *interaction_id);
struct cJSON *voice_options_state_body(const voice_options_t *q, const char *mutation_id);
bool voice_options_state_response(const voice_options_t *q, const struct cJSON *response);

#ifdef __cplusplus
}
#endif

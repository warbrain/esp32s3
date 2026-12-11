#pragma once

#include "local_voice.h"

/* The UI starts a low-priority storage worker. New finals can arrive while
 * it mounts storage, and remain browseable in RAM if storage is unavailable. */
void voice_history_start(void);
void voice_history_append(const local_voice_result_t *result);
uint32_t voice_history_revision(void);

/* Hide history and stop admitting records until owner recovery is complete. */
void voice_history_set_blocked(bool blocked);
/* Erase only history records and their temporary file, before starting the writer. */
bool voice_history_erase_at_boot(void);

/* A zero anchor selects the newest record. Positive steps move to older
 * records. Positions are one-based with the newest first. */
bool voice_history_read(uint32_t anchor, int step, local_voice_result_t *out,
                        unsigned *position, unsigned *total);

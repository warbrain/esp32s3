#pragma once

#include <stdbool.h>

/* The UI submits a local action. Destructive work runs only on the next boot. */
bool voice_owner_request_replace(void);
void voice_owner_prepare_boot(bool (*clear_factory_settings)(void), bool (*reset_available)(void));
bool voice_owner_blocked(void);
/* A completed replacement opens pairing on the first BLE sync. */
bool voice_owner_take_pairing_request(void);

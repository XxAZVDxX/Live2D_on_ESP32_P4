/* ---------------------------------------------------------------------------
 * shims.h — the only API the demo's main.c needs from the shim layer.
 *
 * To let live2d_manager.c #include its usual headers ("settings.h",
 * "storage.h", "bg_data.h") and link against them, this directory supplies
 * minimal versions of all three plus one .c file with the implementations —
 * 10 functions and 1 global in total.
 *
 * See shims.c for the list.
 * ------------------------------------------------------------------------- */
#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Initialise NVS (for the settings_* shim) and mount the SD card at /sdcard.
 * Non-fatal: with no card you still get the background and a log warning. */
void shims_init(void);

/* True once /sdcard is mounted. */
bool shims_sd_mounted(void);

#ifdef __cplusplus
}
#endif

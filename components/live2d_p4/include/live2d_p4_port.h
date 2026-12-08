/* ---------------------------------------------------------------------------
 * live2d_p4_port.h — the platform hooks the renderer needs from your project.
 *
 * The renderer itself is pure ESP-IDF: it talks to the MIPI-DSI framebuffer,
 * the PPA, the cache and FreeRTOS, and nothing else. Everything that depends on
 * your board or your application's storage conventions goes through the four
 * functions below.
 *
 * You do NOT have to implement them. The component ships a default
 * implementation (live2d_port_default.c) that:
 *
 *   - persists settings in NVS, namespace "live2d"
 *   - opens files with plain fopen(), so any mounted VFS path works
 *   - declares the card "always available"
 *
 * That is enough for the bundled demo and for most projects: you mount your own
 * SD card (or SPIFFS/LittleFS) yourself, then pass absolute paths such as
 * "/sdcard/live2d/model.l2d" to l2d_switch_to().
 *
 * Override any hook by defining a strong symbol of the same name in your own
 * component; the weak defaults step aside automatically. Typical reasons:
 *
 *   - you share the card with a USB mass-storage host and need to hand it over
 *     between reads  ->  override l2d_port_sd_acquire / l2d_port_sd_release
 *   - you keep settings in your own store  ->  override the settings hooks
 *   - your app already owns the SD bus and needs a non-blocking check
 *
 * Initialise your storage before calling l2d_create().
 * ------------------------------------------------------------------------- */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------ settings --------------------------------- *
 * Small persistent key/value store. The renderer keeps three keys:
 *
 *   "bg_file"    path of the last SD background, "" when none
 *   "res_mode"   L2D_RES_HIGH / MEDIUM / LOW
 *   "model"      path of the last SD model (written by the app, if it wants
 *                the renderer to restore the model on boot)
 */
esp_err_t l2d_port_settings_init(void);

bool      l2d_port_settings_get_bool(const char *key, bool def);
esp_err_t l2d_port_settings_set_bool(const char *key, bool val);

int32_t   l2d_port_settings_get_i32(const char *key, int32_t def);
esp_err_t l2d_port_settings_set_i32(const char *key, int32_t val);

/* Copy the stored string into `out`. Returns true when a value was found;
 * otherwise `out` receives `def` (which may be NULL). */
bool      l2d_port_settings_get_str(const char *key, char *out, size_t out_len,
                                    const char *def);
esp_err_t l2d_port_settings_set_str(const char *key, const char *val);

/* ------------------------------ storage ---------------------------------- *
 * The renderer reads a model as 5..7 separate files (geometry, up to three
 * texture pages with colour and alpha planes, plus motion). acquire() is
 * called once before that group and release() once after, so an application
 * that multiplexes the card with something else can hold it for the duration.
 *
 * acquire() returning false makes the renderer skip the load entirely -- it
 * logs one warning and keeps drawing the previous frame, it does not fail.
 */
bool l2d_port_sd_acquire(void);
void l2d_port_sd_release(void);

/* True when the card is mounted and usable. */
bool l2d_port_sd_ready(void);

/* ------------------------------ platform --------------------------------- *
 * Called once by l2d_create(). Mount your SD card here if you have not
 * already; the default implementation only initialises NVS.
 */
esp_err_t l2d_port_init(void);

#ifdef __cplusplus
}
#endif

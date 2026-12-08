/* Minimal stand-in for the application's settings module.
 *
 * live2d_manager.c persists eleven keys through these six functions
 * (bg, bg_file, home_bg, home_bg_file, res_mode, l2d_speed, l2d_idle,
 * l2d_autotap, l2d_blink, l2d_breath, scr_brightness). The real project backs
 * them with an app-specific NVS store; here they are plain NVS string/int
 * entries under one namespace, which is enough for the renderer and for
 * screen_backlight.c to behave identically.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void    settings_init(void);
bool    settings_get_bool(const char *key, bool def);
void    settings_set_bool(const char *key, bool val);
int32_t settings_get_i32(const char *key, int32_t def);
void    settings_set_i32(const char *key, int32_t val);
/* Returns true when a stored string was found and copied into `out`. */
bool    settings_get_str(const char *key, char *out, size_t out_len, const char *def);
void    settings_set_str(const char *key, const char *val);

#ifdef __cplusplus
}
#endif

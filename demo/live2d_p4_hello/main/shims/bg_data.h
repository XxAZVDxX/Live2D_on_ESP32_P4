/* Minimal stand-in for the application's background-name table.
 *
 * live2d_manager.c links against hiyori_bg_names[HIYORI_BG_COUNT] and nothing
 * else from this header. The bitmaps themselves are not needed: slots 0..4
 * render a solid fallback colour inside the renderer, and real artwork is
 * loaded from the SD card as raw 480x800 RGB565 via hiyori_set_background_file().
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#define HIYORI_BG_COUNT 5

extern const char *const hiyori_bg_names[HIYORI_BG_COUNT];

#ifdef __cplusplus
}
#endif

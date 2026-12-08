#pragma once

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include "esp_err.h"

/* Render frame buffer: full panel resolution (480x800). The scanline
 * rasterizer makes full-resolution rendering fast enough, so there is no
 * need for the previous half-resolution + 2x upscale (which blurred detail). */
#define HIYORI_FB_W 480
#define HIYORI_FB_H 800

/* Full-resolution frame handed to LVGL (matches the 480x800 panel). */
#define HIYORI_DISP_W 480
#define HIYORI_DISP_H 800

/**
 * Create the Live2D renderer: allocates a double-buffered HIYORI_FB_W x HIYORI_FB_H
 * RGB565 frame buffer and starts the render task. The frame is shown via LVGL
 * (see hiyori_get_frame_buffer / hiyori_set_frame_cb).
 */
esp_err_t hiyori_create(void);

/**
 * Publish the current LVGL touch state to the renderer. Coordinates are in
 * display space; LVGL remains the sole touch reader.
 */
void hiyori_set_touch_point(int pressed, int x, int y);

/**
 * Return the most recently completed frame buffer (HIYORI_DISP_W x HIYORI_DISP_H
 * RGB565), ready for 1:1 display.
 */
const void *hiyori_get_frame_buffer(void);

/**
 * Release the buffer returned by the previous hiyori_get_frame_buffer() call.
 *
 * The render loop double-buffers, but the consumer (LVGL) and the producer run
 * on different tasks with no other synchronisation: without this ack the loop
 * would hand out buffer N+1 while LVGL is still flushing buffer N, producing
 * visible tearing. Call it only after the buffer has really been consumed —
 * i.e. after a successful lvgl_port_lock() around lv_image_set_src(). If the
 * consumer never calls it the loop degrades to ~20 FPS instead of blocking.
 */
void hiyori_frame_consumed(void);

/**
 * Release the current buffer without telling the render loop that a full
 * display period has elapsed.
 *
 * Call it when the frame was rendered but deliberately not shown (LVGL was
 * busy, or the image widget is hidden). hiyori_frame_consumed() also rebases
 * the recycle deadline, which is only correct for frames that really reached
 * the display; skipping a frame through that call would make the loop think it
 * already spent its period and produce bursts of simulation catch-up.
 */
void hiyori_frame_dropped(void);

/**
 * Register a callback invoked (from the render task) after each completed
 * frame. Use it to refresh the LVGL image (e.g. lv_obj_invalidate()).
 */
void hiyori_set_frame_cb(void (*cb)(void));

/** Currently selected background index (see bg_data.h). */
int hiyori_get_background(void);

/**
 * Load a background image from the SD card: a raw 480x800 RGB565 file
 * (e.g. "/sdcard/background/foo.rgb565"). Pass NULL/"" to go back to the
 * built-in / animated backgrounds. The switch is applied by the render task
 * on the next frame.
 */
void hiyori_set_background_file(const char *path);

/* Render resolution modes: the model + background are rasterised at a lower
 * resolution, then nearest-neighbour upscaled to the 480x800 panel. Lower
 * modes trade sharpness for much higher rasterisation throughput. */
#define HIYORI_RES_HIGH   0   /* 480x800 */
#define HIYORI_RES_MEDIUM 1   /* 240x400 */
#define HIYORI_RES_LOW    2   /* 120x200 */

/**
 * Return the currently selected resolution mode.
 */
int hiyori_get_resolution(void);

/**
 * Switch the displayed Live2D model. The switch is applied by the render task
 * on the next frame (this function only queues the request and returns).
 *
 * To go back to the model baked into flash, pass NULL/"" for l2d_path.
 * Otherwise pass full paths to a .l2d file and its texture page(s):
 *   l2d_path   -> e.g. "/sdcard/Haru_data/data/Haru.l2d"
 *   rgb_path   -> e.g. ".../Haru_tex.rgb565"
 *   alpha_path -> e.g. ".../Haru_tex.alpha"
 *   rgb1_path / alpha1_path -> optional second texture page (NULL/"" if none).
 *   rgb2_path / alpha2_path -> optional third texture page (NULL/"" if none).
 *   motion_path             -> optional baked idle motion (NULL/"" if none).
 *                              When present the model plays its OWN idle
 *                              animation; otherwise a generic idle is used.
 */
void hiyori_switch_to(const char *l2d_path, const char *rgb_path, const char *alpha_path,
                      const char *rgb1_path, const char *alpha1_path,
                      const char *rgb2_path, const char *alpha2_path,
                      const char *motion_path);

/**
 * Name of the currently displayed model (the SD model's file basename, or
 * "haru" for the built-in model). Empty when nothing is loaded — which is
 * normal on a build without baked-in assets until an SD model is applied.
 * Useful for a UI label.
 */
const char *hiyori_model_name(void);

#ifdef __cplusplus
}
#endif

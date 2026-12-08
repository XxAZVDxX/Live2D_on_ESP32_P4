/* ---------------------------------------------------------------------------
 * live2d_p4.h - Live2D Cubism model renderer for ESP32-P4
 *
 * The renderer owns its own PSRAM framebuffers, rasterises the model with a
 * scanline band renderer on both cores and publishes a finished RGB565 frame.
 * It has no LVGL, panel or filesystem dependency: you call l2d_get_frame_buffer()
 * and decide where the pixels go - an lv_image widget, the MIPI-DSI
 * framebuffer, a JPEG encoder, anything.
 *
 * Typical use:
 *
 *     l2d_create();
 *     l2d_switch_to("/sdcard/Hiyori/hiyori.l2d",
 *                   "/sdcard/Hiyori/tex.rgb565", "/sdcard/Hiyori/tex.alpha",
 *                   NULL, NULL, NULL, NULL, NULL);
 *
 *     for (;;) {
 *         const void *fb = l2d_get_frame_buffer();
 *         if (fb) {
 *             present(fb);          // LVGL, DSI framebuffer, ...
 *             l2d_frame_consumed(); // hand the buffer back to the render loop
 *         }
 *         vTaskDelay(pdMS_TO_TICKS(10));
 *     }
 *
 * A default platform implementation (NVS settings, plain fopen() file access)
 * ships with the component, so the snippet above works as-is. See
 * live2d_p4_port.h to override NVS or SD-card arbitration.
 * ------------------------------------------------------------------------- */
#pragma once

#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Render frame buffer: full panel resolution (480x800). The scanline
 * rasterizer makes full-resolution rendering fast enough, so there is no
 * need for a lower-resolution pass plus upscale (which blurred detail). */
#define L2D_FB_W 480
#define L2D_FB_H 800

/* Full-resolution frame handed to the consumer (matches the 480x800 panel). */
#define L2D_DISP_W 480
#define L2D_DISP_H 800

/**
 * Create the renderer: allocates a double-buffered L2D_FB_W x L2D_FB_H RGB565
 * frame buffer and starts the render task. Returns ESP_ERR_INVALID_STATE if it
 * is already running.
 *
 * Also calls l2d_port_init() once, so your storage is ready before the first
 * l2d_switch_to().
 */
esp_err_t l2d_create(void);

/**
 * Publish the current touch state to the renderer. Coordinates are in display
 * space; whoever owns the touch controller remains the sole touch reader.
 */
void l2d_set_touch_point(int pressed, int x, int y);

/**
 * Return the most recently completed frame buffer (L2D_DISP_W x L2D_DISP_H
 * RGB565), ready for 1:1 display, or NULL when no new frame is available.
 */
const void *l2d_get_frame_buffer(void);

/**
 * Release the buffer returned by the previous l2d_get_frame_buffer() call.
 *
 * The render loop double-buffers, but consumer and producer run on different
 * tasks with no other synchronisation: without this ack the loop would hand out
 * buffer N+1 while the consumer is still reading buffer N, producing visible
 * tearing. Call it only after the buffer has really been consumed - e.g. after
 * a successful lvgl_port_lock() around lv_image_set_src(). If the consumer never
 * calls it the loop degrades to a low frame rate instead of blocking.
 */
void l2d_frame_consumed(void);

/**
 * Release the current buffer without telling the render loop that a full
 * display period has elapsed.
 *
 * Call it when the frame was rendered but deliberately not shown (the consumer
 * was busy, or the widget is hidden). l2d_frame_consumed() also rebases the
 * recycle deadline, which is only correct for frames that really reached the
 * display; skipping a frame through that call would make the loop think it
 * already spent its period and produce bursts of simulation catch-up.
 */
void l2d_frame_dropped(void);

/**
 * Register a callback invoked (from the render task) after each completed
 * frame. Use it to refresh the consumer (e.g. lv_obj_invalidate()).
 */
void l2d_set_frame_cb(void (*cb)(void));

/** Currently selected background index. */
int l2d_get_background(void);

/**
 * Load a background image: a raw L2D_DISP_W x L2D_DISP_H RGB565 file
 * (e.g. "/sdcard/background/foo.rgb565"). Pass NULL/"" to go back to the
 * animated gradient. The switch is applied by the render task on the next
 * frame.
 */
void l2d_set_background_file(const char *path);

/* Render resolution modes: model + background are rasterised at a lower
 * resolution, then nearest-neighbour upscaled to the panel. Lower modes trade
 * sharpness for much higher rasterisation throughput. */
#define L2D_RES_HIGH   0   /* 480x800 */
#define L2D_RES_MEDIUM 1   /* 240x400 */
#define L2D_RES_LOW    2   /* 120x200 */

/** Return the currently selected resolution mode. */
int l2d_get_resolution(void);

/**
 * Switch the displayed model. The switch is applied by the render task on the
 * next frame (this function only queues the request and returns).
 *
 * Pass full paths to a .l2d file and its texture page(s):
 *   l2d_path   -> e.g. "/sdcard/Haru/data/Haru.l2d"
 *   rgb_path   -> e.g. ".../Haru_tex.rgb565"
 *   alpha_path -> e.g. ".../Haru_tex.alpha"
 *   rgb1_path / alpha1_path -> optional second texture page (NULL/"" if none)
 *   rgb2_path / alpha2_path -> optional third texture page (NULL/"" if none)
 *   motion_path             -> optional baked idle motion (NULL/"" if none).
 *                              When present the model plays its OWN idle
 *                              animation; otherwise a generic idle is used.
 */
void l2d_switch_to(const char *l2d_path, const char *rgb_path, const char *alpha_path,
                   const char *rgb1_path, const char *alpha1_path,
                   const char *rgb2_path, const char *alpha2_path,
                   const char *motion_path);

/**
 * Name of the currently displayed model (the SD model's file basename). Empty
 * when nothing is loaded. Useful for a UI label.
 */
const char *l2d_model_name(void);

#ifdef __cplusplus
}
#endif

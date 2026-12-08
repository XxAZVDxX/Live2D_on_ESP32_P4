/**
 * live2d_manager.c — Replay the baked Hiyori Live2D model on ESP32-P4.
 *
 * The model mesh/UV/deformer data was baked on the host by tools/bake_moc3.c
 * into a compact "L2D1" blob (hiyori.l2d), and the texture atlas was converted
 * by tools/convert_texture.py into raw RGB565 + alpha. All three are embedded
 * into flash via EMBED_FILES and loaded at boot.
 *
 * Each frame: parameters -> deform vertices (base + sum(param*weight)) ->
 * rasterize drawables back-to-front with alpha blending -> LVGL image.
 */

#include "live2d_p4.h"
#include "live2d_p4_port.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_timer.h"
#include "esp_cache.h"
#include "driver/ppa.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <string.h>

static const char *TAG = "live2d";

#define TEX_SZ_DEF 512
#define RB_W   L2D_FB_W
#define RB_H   L2D_FB_H

#include "l2d_embedded_model.h"
#if L2D_HAVE_EMBEDDED_MODEL
#if __has_include("hiyori_data.h")
#include "hiyori_data.h"
#endif
#endif

/* Legacy index-based background slots. The bitmaps they used to point at are
 * gone: those indices now render the solid fallback. The count is kept because
 * it doubles as the index of the animated gradient slot (BG_ANIM_SLOT). */
#define L2D_BG_COUNT 5

/* ---------------- state ---------------- */
static float touchSensitive = 40.0f; /* touch-sensitive drawables (0/1), size D */
#define MAX_TEX 3
/* The texture atlas edge length is decided at export time (256/512/1024) and
 * inferred here from the on-disk file length, so a model exported at any
 * supported size loads without recompiling. Defaults to 512 until a model is
 * parsed, which is what the RGB565 alpha pass uses before the first load. */
static int        s_tex_sz = TEX_SZ_DEF;
/* Texture pages, s_tex_sz^2 texels each, packed as RGB565 in the low 16 bits
 * and the 8-bit alpha in bits 24..31. Colour and coverage live in ONE 32-bit
 * word, so the rasteriser's two PSRAM loads per texel (a 1-byte alpha page plus
 * a 2-byte colour page, each far larger than the 256 KB L2) collapse into a
 * single load plus one address computation. Unlike an RGB1555 pack this keeps
 * the atlas alpha byte-for-byte, so soft antialiased edges stay soft. */
static uint32_t *s_tex[MAX_TEX] = { NULL };
#define L2D_TEX_RGB(t) ((uint16_t)((uint32_t)(t) & 0xFFFFu))   /* RGB565 */
#define L2D_TEX_A(t)   ((int)((uint32_t)(t) >> 24))             /* 0..255 */
static int        s_tex_count = 1;   /* number of loaded texture atlases */
static uint16_t *s_fb    = NULL;   /* current render target (one of s_disp_buf) */
/* Triple-buffered 480x800 RGB565. Two buffers are not enough to overlap the
 * software rasteriser (~30 ms/frame) with LVGL's refresh cycle: with two, the
 * buffer we want to draw into is either on screen or still being flushed, so
 * the loop had to block until the consumer acked. With three there is always a
 * free buffer while the other two are "on screen" and "still owned by LVGL",
 * so publishing degrades from a blocking handoff to a pointer swap and a
 * dropped frame costs nothing instead of a whole refresh period. */
static uint16_t *s_disp_buf[3] = { NULL, NULL, NULL };
static int        s_render_idx = 0;  /* buffer we render into this frame */
static volatile int s_disp_idx = 0;  /* buffer LVGL may read (most recent complete) */
/* Buffer LVGL still owns (handed out, not yet acked). -1 when nothing is
 * outstanding. Reserved together with s_disp_idx, which always leaves at
 * least one of the three buffers free for the render loop. */
static volatile int s_held_idx = -1;
/* 1 while LVGL has not yet acknowledged the buffer pointed to by s_disp_idx.
 * The render loop waits for it before recycling that buffer (see
 * l2d_frame_consumed()), with a timeout so a stalled consumer only slows
 * the loop down instead of deadlocking it.
 *
 * The wait is bounded by a *fixed deadline*, not by a fresh 60 ms window per
 * frame. A per-frame window makes the ceiling independent of the actual
 * rasterisation cost: every frame that LVGL does not ack within 60 ms costs
 * exactly 60 ms, so the loop settles at ~60 ms/frame (~12.5 fps) even when the
 * software rasteriser finishes in a few ms. Anchoring the deadline to the
 * previous publish makes the budget a period instead of a per-frame penalty:
 * the loop can then run several frames inside one display refresh, and the
 * only cost is that a buffer gets recycled once LVGL has fallen a full period
 * behind (a single torn frame in the worst case, never a crash). */
static volatile int s_frame_pending = 0;
/* Timestamp (esp_timer_get_time) at which the buffer LVGL is holding may be
 * recycled again, i.e. when the frame-pending window started. Read by the
 * render loop only; see the wait in hiyori_task(). */
static volatile int64_t s_disp_done_us = 0;
static void     (*s_frame_cb)(void) = NULL;
/* Handoff-rate accumulator for l2d_frame_consumed(). Kept at file scope so
 * the pause/resume path can reset the window: the loop stops publishing while
 * paused, and a window that spans the pause would report a bogus rate (the
 * "fps: 1.42" reading) as its first sample after resuming. */
static int64_t  s_fps_t0 = 0;
static uint32_t s_fps_n = 0;

/* Legacy index-based background slots remain accepted by the manager API, but
 * carry no bitmaps any more: the pickers expose only SD-card images, so those
 * slots render the solid fallback. L2D_BG_COUNT is still the animated
 * gradient's slot index. */
#define BG_ANIM_SLOT L2D_BG_COUNT
#define BG_TOTAL     (L2D_BG_COUNT + 1)

static const uint16_t *s_bg = NULL;   /* background used for the current frame */
static volatile int s_bg_idx = 0;     /* selected background index */
static volatile int s_bg_none = 1;    /* no SD background selected: use solid fill */
static int s_anim_bg = 0;             /* current background is the animated one */
static int s_last_bg_idx = -1;        /* detect switches to force a full repaint */
static int s_full_repaint = 0;        /* remaining full-screen repaints after a switch */
static uint16_t s_anim_row[RB_H];     /* per-row colours of the animated gradient */
static uint32_t s_row_work[RB_H];     /* per-row triangle-work estimate (band split) */

/* Dirty-rectangle background clear. Repainting the whole 480x800 background
 * costs ~14 ms/frame, yet the character only covers a fraction of it. We clear
 * just the region that needs it: the current frame's character bbox (the
 * background under the character must be fresh before alpha blending) unioned
 * with the bbox the *same* back buffer was left with two frames ago (those
 * pixels belong to a stale pose and would otherwise ghost). Both back buffers
 * keep their own remembered bbox. A remembered box of -1 forces a full clear,
 * which is also what a background/motion switch or a resolution change wants. */
static int s_bbox_x0[3] = { -1, -1, -1 }, s_bbox_y0[3] = { -1, -1, -1 };
static int s_bbox_x1[3] = { -1, -1, -1 }, s_bbox_y1[3] = { -1, -1, -1 };
/* Pixels added around a dirty rectangle. Triangle coverage is bounded exactly
 * by its vertices, but the span fill rule (ceil(xL-0.5)..floor(xR-0.5)) and the
 * sub-pixel snapping can spill a pixel past the vertex bounds, so pad a little
 * rather than risk a one-pixel ghost seam. */
#define L2D_CLEAR_MARGIN 2
/* Character bbox of the current frame, in render-resolution pixels. Written by
 * the animation/projection pass before the workers start, so both band workers
 * can read it without synchronisation. */
static int s_char_x0 = 0, s_char_y0 = 0, s_char_x1 = -1, s_char_y1 = -1;

/* SD-card background: a raw 480x800 RGB565 file loaded from the SD card
 * (e.g. /sdcard/background/foo.rgb565). Selected from the settings UI; the
 * render task applies the switch so it never races with rasterisation. */
static uint16_t *s_bg_sd = NULL;        /* decoded 480x800 RGB565 from SD */
static volatile int s_bg_sd_active = 0; /* render the SD background */
static volatile int s_bg_sd_pending = 0; /* a queued SD background switch */
static char s_sw_bg[160] = "";          /* queued SD background path */

static int s_P = 0, s_D = 0, s_totalVerts = 0;
static float   *s_base = NULL;     /* base vertex positions (params=0), totalVerts*2 */
static float   *s_uv   = NULL;     /* vertex UVs, totalVerts*2 */
static float   *s_pos  = NULL;     /* deformed positions, totalVerts*2 */
static float   *s_sx   = NULL;     /* screen-space X, totalVerts */
static float   *s_sy   = NULL;     /* screen-space Y, totalVerts */
static uint16_t *s_idx = NULL;     /* triangle indices (concatenated) */

#define MAX_MASK_PER_DRAW 12

typedef struct {
    int    order;
    int    blend;
    float  opacity;
    int    vcount, icount;
    int    vbase, ibase;
    int    mask_count;
    int    mask[MAX_MASK_PER_DRAW]; /* drawable indices of the clip masks */
    uint8_t flags;     /* csmGetDrawableConstantFlags */
    int    is_mask;    /* this drawable is itself used as a clip mask */
    int    tex;        /* texture atlas index (0/1) */
    int    mask_k;     /* precomputed mask-buffer slot of mask[0], -1 = none */
} hiyori_drawable_t;
static hiyori_drawable_t *s_draw = NULL;
static float              *s_draw_op = NULL;   /* per-drawable opacity for this frame */
/* v3 opacity bindings: the driver parameter index (-1 = static opacity) and the
 * 5 control points Core samples evenly across the driver's [min,max] range.
 * When a drawable has a driver, the curve REPLACES s_draw[].opacity — a plain
 * "static x curve" cannot work because several drawables are baked at 0 and are
 * only meant to appear while the driver is high (e.g. hiyori's eye-smile shapes). */
static int                *s_draw_op_param = NULL;
static float              *s_draw_op_cp = NULL;
/* s_draw_op[] scaled to 0..255 once per frame, so the rasterizer does not
 * repeat a float multiply + int convert for every drawable and every worker. */
static int                *s_draw_op255 = NULL;
static int   *s_order = NULL;      /* drawable indices sorted by render order */

/* Clip-mask coverage is stored at HALF resolution (240x400) so models with
 * many masks (e.g. mao_pro has 40) fit in PSRAM: 40 x 96KB = ~3.8MB instead
 * of 40 x 384KB = 15MB. */
#define MAX_MASKS 48
#define MASK_W (RB_W >> 1)
#define MASK_H (RB_H >> 1)

/* Render resolution (selectable from the settings UI). The model + background
 * are rasterised at s_rw x s_rh, then nearest-neighbour upscaled to the
 * 480x800 display buffer (s_rscale = RB_W / s_rw = 1, 2 or 4). */
static int s_rw = RB_W, s_rh = RB_H;      /* render resolution */
static int s_rscale = 1;                  /* upscale factor: RB_W / s_rw */
/* s_rw/RB_W and s_rh/RB_H as floats: the vertex projection runs once per vertex
 * per frame and the two ratios only change when the resolution does, so the
 * divisions are hoisted out of the hot loop. Kept in sync by
 * hiyori_apply_resolution(). */
static float s_prj_x = 1.0f, s_prj_y = 1.0f;
static int s_mw = MASK_W, s_mh = MASK_H;  /* clip-mask resolution = render / 2 */
static uint16_t *s_rb = NULL;             /* render target for downscaled modes */
static ppa_client_handle_t s_ppa_srm = NULL;   /* hardware scaler for reduced-res modes */
static volatile int s_res_pending = 0;    /* queued resolution change */
static volatile int s_res_mode = L2D_RES_HIGH;

/* When set, no model is loaded yet: the renderer draws only the background
 * ("null" boot state) and skips all character rasterization. Cleared as soon
 * as a model is applied (hiyori_apply_switch). */
static volatile int s_no_model = 0;

static int      s_K = 0;                  /* number of unique mask drawables */
static int      s_mask_drawable[MAX_MASKS]; /* drawable index of each mask */
static uint8_t *s_mask_buf[MAX_MASKS];     /* coverage buffers, MASK_W*MASK_H */
/* Reverse map: for each mask slot, the drawables it clips. Built once at load
 * time so the per-frame mask clear does not have to scan all drawables. */
static int      s_mask_ubase[MAX_MASKS + 1]; /* offsets into s_mask_users */
static int     *s_mask_users = NULL;         /* drawable indices, grouped by slot */
#define CFLAG_INVERTED_MASK (1u << 3)

static float *s_pmin = NULL, *s_pmax = NULL, *s_pdef = NULL, *s_pprobe = NULL;
/* v3 bakes deformations sampled at s_pprobe[p] instead of at 1.0, so the
 * per-frame contribution has to be rescaled by v / s_pprobe[p]. */
static int    s_v3 = 0;
/* v5 replaces the single linear probe with a piecewise-linear multi-keyform
 * table, so s_pprobe[p] holds the int16 quantum of parameter p instead. */
static int    s_v5 = 0;

/* sparse deformer weights: entry = (global vertex index, dx, dy) */
static int      s_w_entries = 0;
static uint32_t *s_w_vert = NULL;
static float    *s_w_dx   = NULL;
static float    *s_w_dy   = NULL;
static int      *s_w_off  = NULL;  /* per-parameter offset into the arrays, size P+1 */

/* v5 per-parameter keyform table. Each parameter stores K keyform values and,
 * for every entry, K consecutive int16 (dx, dy) pairs already divided by the
 * quantum. The runtime linearly interpolates between the two keyforms that
 * bracket the current parameter value; offsets are additive over the
 * all-parameters-zero base pose exactly like v3/v4.
 *   s_w_nk[p]    keyform count K of parameter p
 *   s_w_koff[p]  offset of parameter p's K keyform values into s_w_key (size P+1)
 *   s_w_dqoff[p] offset of parameter p's int16 pairs into s_w_dq (size P+1)
 *   s_w_dq[]     per entry: K pairs of (dx, dy), stride 2*K shorts */
static int    *s_w_nk    = NULL;
static int    *s_w_koff  = NULL;
static int    *s_w_dqoff = NULL;
static float  *s_w_key   = NULL;
static short  *s_w_dq    = NULL;

/* parameter indices we animate */
static int s_p_anglex = -1, s_p_angley = -1, s_p_anglez = -1;
static int s_p_breath = -1, s_p_eyel = -1, s_p_eyer = -1;
/* pose parameters randomized for idle / touch-triggered pose changes */
static int s_p_bodyx = -1, s_p_bodyy = -1, s_p_bodyz = -1;
static int s_p_arml = -1, s_p_armr = -1;
static int s_p_mouth_open = -1, s_p_eyeballx = -1, s_p_eyebally = -1;
static int s_p_ahoge = -1;

/* model bounds + screen transform */
static float s_xmin, s_xmax, s_ymin, s_ymax;
static float s_scale, s_ox, s_oy;

/* Core's nominal canvas (canvas size in pixels, plus pixels-per-unit). The
 * official runtime scales the *nominal* canvas - never the currently visible
 * vertex bounds - so the model keeps one fixed zoom for every pose. Bounds
 * fitting instead made the whole model resize whenever an arm moved: measured
 * swing was 1.82x for haru_ja and 1.53x for haru_greeter_ja. */
static float s_canvas_w, s_canvas_h, s_ppu;

/* Background clear rectangle. The render target is double-buffered and the
 * character's arm/eye motion during tap animations makes any dirty-rectangle
 * scheme leave stale pixels (ghost hands/eyes), so the whole screen is cleared
 * every frame and this is effectively always the full buffer. */
static int s_clr_x0 = 0, s_clr_y0 = 0, s_clr_x1 = RB_W - 1, s_clr_y1 = RB_H - 1; /* rect to clear */

static TaskHandle_t s_task = NULL;
static float s_time = 0.0f;
static int s_frames = 0;

/* dual-core rasterization: each worker owns a disjoint band of scanlines and
 * rasterizes the full model (back-to-front) into only its own rows. Because
 * blending is per-pixel and the two bands never overlap, the result is
 * identical to the single-threaded pass. */
static TaskHandle_t s_worker_task[2] = { NULL, NULL };
static int s_worker_y0[2], s_worker_y1[2];
static SemaphoreHandle_t s_done_sem = NULL;

/* Profiling instrumentation. The counters are read only by the ESP_LOGD
 * diagnostic block at the end of hiyori_task(), so they are compiled out
 * entirely unless the build's log level can actually emit that block. That
 * matters because the timing sites sit on the per-frame hot path: each one
 * costs an esp_timer_get_time() call, and the rasterizer workers share the
 * 64-bit counters (a libatomic read-modify-write per band per frame).
 * Raise CONFIG_LOG_MAXIMUM_LEVEL to 4 (Debug) in menuconfig to get them back. */
/* Flip to 1 to force the frame profiling report on at INFO level without
 * rebuilding the whole project at Debug log level. Leave at 0 for release. */
#ifndef L2D_PROF_FORCE
#define L2D_PROF_FORCE 1
#endif

#if L2D_PROF_FORCE || (defined(CONFIG_LOG_MAXIMUM_LEVEL) && (CONFIG_LOG_MAXIMUM_LEVEL >= 4))
#define L2D_PROF 1
#else
#define L2D_PROF 0
#endif

#if L2D_PROF
/* Start a timing region; expands to a declaration so the region is free when off. */
#define L2D_PROF_T0(v)      int64_t v = esp_timer_get_time()
/* Close a timing region started with L2D_PROF_T0. */
#define L2D_PROF_END(c, v)  ((c) += (uint64_t)(esp_timer_get_time() - (v)))
/* Count a raw quantity. */
#define L2D_PROF_N(c, n)    ((c) += (uint32_t)(n))
#else
#define L2D_PROF_T0(v)
#define L2D_PROF_END(c, v)  ((void)0)
#define L2D_PROF_N(c, n)    ((void)0)
#endif

/* profiling counters */
#if L2D_PROF
static uint64_t s_t_deform = 0, s_t_draw = 0;
static uint64_t s_t_touch = 0, s_t_cb = 0;
static uint64_t s_t_clear = 0, s_t_mask = 0, s_t_tris = 0;
static uint32_t s_bbox_mask = 0, s_bbox_draw = 0;
#endif

/* Frame pacing budget for the ack wait in hiyori_task().
 *
 * With three display buffers the ack is no longer on the critical path: the
 * render loop only waits when all three buffers are in flight (LVGL holding two
 * of them while we want the third), which takes a consumer that is a full
 * double-refresh behind. That is exactly the "LVGL stalled" case, so the wait
 * exists only as a safety valve - not as the pacing mechanism it used to be
 * when two buffers forced a wait on every frame.
 *
 * 16 ms = one 60 Hz refresh. Waiting longer than one refresh cannot help: if the
 * ack has not arrived by then the consumer skipped a whole cycle, and the older
 * of the two buffers it holds is already a better frame to drop than the one we
 * are about to draw. */
#define L2D_FRAME_BUDGET_US 16000

/* Hard cap on a single pass through the wait, so a consumer that never acks at
 * all (Live2D view hidden, LVGL permanently saturated) degrades into
 * "overwrite the oldest complete frame" instead of spinning at full speed. */
#define L2D_FRAME_WAIT_CAP_US 16000

/* Back-off applied when the consumer (LVGL flush) has not released the previous
 * frame yet. Free-running the rasteriser starves the flush of PSRAM bandwidth:
 * measured 28.5 rendered fps but only 15 fps reaching the panel, because the
 * flush memcpy of a full frame competes with the rasteriser's writes. Sleeping
 * here hands the memory bus back so the flush can finish, and the displayed
 * rate goes up even though fewer frames are rendered.
 *
 * Kept short now that rendering happens at 240x400 and is upscaled by the PPA:
 * the rasteriser only touches a quarter of the pixels, so it no longer needs
 * much of a pause to leave the flush its bandwidth. */
#define L2D_PACE_BUSY_MS 3

/* Touch input is published by LVGL so the touch controller has only one reader. */
static portMUX_TYPE s_touch_input_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile int s_touch_input_down = 0;
static volatile int s_touch_input_x = 0;
static volatile int s_touch_input_y = 0;
static float s_t_ax = 0.0f;          /* touch ParamAngleX offset (deg) */
static float s_t_ay = 0.0f;          /* touch ParamAngleY offset (deg) */
static float s_blink_start = -1.0f;  /* s_time when tap-blink began, -1 = idle */
static int   s_touch_down = 0;
static float s_touch_down_t = 0.0f;
/* ---------------- user configuration (persisted in NVS) ----------------
 * These are read/written by the Live2D config panel (ui_live2d.c) and applied
 * by the render task. All are plain scalars so the render task can read them
 * without locking; the panel only ever writes whole values. */
static float s_cfg_speed      = 1.0f;   /* animation speed multiplier (0.25..2.0) */
static int   s_cfg_idle       = 1;      /* play the model's baked idle motion */
static int   s_cfg_autotap    = 1;      /* randomly play tap motions on their own */
static int   s_cfg_blink      = 1;      /* procedural blink (models without idle) */
static int   s_cfg_breath     = 1;      /* procedural breathing (models without idle) */
static float s_cfg_touch      = 1.0f;   /* touch sensitivity multiplier (0..2) */
static float s_cfg_follow     = 1.0f;   /* head-follow strength multiplier (0..2) */
static float s_cfg_scale      = 1.0f;   /* model zoom multiplier (0.5..1.5) */
static float s_cfg_offset_x   = 0.0f;   /* model horizontal offset (-0.5..0.5 of width) */
static float s_cfg_offset_y   = 0.0f;   /* model vertical offset (-0.5..0.5 of height) */

/* random idle pose: body/arm/expression params eased toward random targets */
#define POSE_MAX 32
static int   s_pose_param[POSE_MAX];
static int   s_pose_n = 0;
static float s_pose_target[POSE_MAX];
static float s_pose_cur[POSE_MAX];
static float s_pose_timer = 0.0f;

/* model switching (from SD card, or back to the embedded model) */
static volatile int s_switch_pending = 0;
static char s_sw_l2d[160];
static char s_sw_rgb[160];
static char s_sw_alpha[160];
static char s_sw_rgb1[160];
static char s_sw_alpha1[160];
static char s_sw_rgb2[160];
static char s_sw_alpha2[160];
static char s_sw_motion[160];
static char s_model_name[48];

/* motion3.json baked replay: sampled motions loaded from the SD card. Each
 * model bakes its own idle motion (index 0, loops) plus its tap motions
 * (index 1..N, one-shot) into <model>.motion. The idle drives the base pose
 * and part opacities; a tap is layered on top and triggered by a quick touch
 * or a random timer. */
typedef struct {
    uint8_t  target;    /* 0 = parameter, 1 = part selector, 2 = drawable opacity */
    uint32_t index;     /* parameter index, part index, or drawable index */
    uint32_t count;     /* sample count */
    float   *samples;   /* sampled curve values (count floats) */
} hiyori_motion_curve_t;

typedef struct {
    float   duration;
    int     loop;
    int     curve_count;
    hiyori_motion_curve_t *curves;
} hiyori_motion_t;

static int   s_motion_count = 0;
static hiyori_motion_t *s_motions = NULL;
static int   s_motion_active = -1;   /* tap motion index, -1 = idle only */
static float s_motion_start = 0.0f;  /* scaled motion time when the tap began */
static float s_motion_timer = 0.0f;  /* countdown to the next auto tap */
/* Whether motion 0 (the baked idle) actually animates anything. A blob whose
 * idle curves are all flat, or that only drives part selectors, would freeze
 * the model on a single pose, so the renderer falls back to the procedural idle
 * in that case instead of trusting the file. */
static int   s_motion_idle_ok = 0;

/* Per-parameter flag: 1 when motion 0 (the baked idle) writes that parameter.
 * The procedural idle leaves those alone so the model's own animation wins, and
 * fills in every other parameter so the model still visibly moves even when the
 * baked idle only drives part opacities (or parameters this model's table does
 * not expose). */
static uint8_t *s_motion_drv = NULL;
static int      s_motion_drv_n = 0;

/* Selective-application filters for hiyori_motion_eval_one(): when s_eval_only
 * is set, a target-0 curve only lands if its parameter is flagged there; when
 * s_eval_skip_params is set, no target-0 curve lands at all. Both are 0/NULL
 * for the tap layer, which always writes every parameter it owns. */
static const uint8_t *s_eval_only = NULL;
static int            s_eval_skip_params = 0;

/* Candidate indices for a touch / auto tap.
 *
 * The baker does not preserve the model's motion groups, so the device only
 * sees durations. hiyori_free bakes 8 motions whose Meta.Loop is ALL true, and
 * the three idle clips are the longest of the set (4.7 s / 5.9 s / 8.6 s), so
 * "random index in 1..N-1" picked a long looping idle more often than not and
 * the model appeared to get stuck in the wrong animation instead of playing a
 * short reaction and falling back to idle.
 *
 * A tap therefore only ever plays motions that are clearly shorter than the
 * idle (index 0), ranked shortest first and capped at MOTION_TAP_MAX so the
 * picks spread over several clips. That keeps the real reaction motions (the
 * short Tap / Flick clips) and drops every idle. If nothing qualifies the table
 * stays empty and the caller falls back to any non-idle motion. */
#define MOTION_TAP_MAX 4

static int s_tap_pick[MOTION_TAP_MAX];
static int s_tap_n = 0;
static int s_tap_next = 0;

/* Size of the v3 motion-sound table baked into the .motion header. The demo
 * plays no audio, but the table is still part of the on-disk layout, so its
 * byte size must be known to skip past it. */
#define MOTION_SOUND_ENTRIES  64
#define MOTION_SOUND_NAME_MAX 48

/* ---------------- CubismPose ----------------
 * A model with a *.pose3.json shows several mutually exclusive parts (two arm
 * poses, alternate outfits) and a pose machine elects which one is visible.
 * Nothing in the model hides the others: every part starts at opacity 1, so a
 * naive renderer draws every variant at once ("several arm positions at the
 * same time").
 *
 * The motion3.json "PartOpacity" curves name *parts*, not parameters; those
 * names are not model parameters at all, so their values are kept in a
 * selector slot keyed by part index (see hiyori_motion_eval_one). Each frame
 * the machine fades the elected member in and clips the others, then folds the
 * result into per-drawable opacity.
 *
 * The group table is baked into the .motion header by tools/bake_motion.py. */
#define POSE_MAX_GROUPS  16
#define POSE_MAX_MEMBERS 8
#define POSE_STRIDE      (2 * POSE_MAX_MEMBERS + 2)
#define POSE_TABLE_ENTRIES (POSE_MAX_GROUPS * POSE_STRIDE)
#define POSE_FADE_OFFSET (1 + 2 * POSE_MAX_MEMBERS)
#define POSE_KIND_PARAM  1
#define POSE_KIND_PART   0
#define POSE_EPSILON     0.001f
#define POSE_PHI         0.5f
#define POSE_BACK_OPACITY_THRESHOLD 0.15f
/* size of the pose table baked into a v2 .motion header */
#define MOTION_POSE_ENTRIES POSE_TABLE_ENTRIES

typedef struct {
    int   kind;      /* POSE_KIND_PARAM or POSE_KIND_PART */
    int   index;     /* parameter index or part index */
    float opacity;
} pose_member_t;

typedef struct {
    int count;
    pose_member_t members[POSE_MAX_MEMBERS];
} pose_group_t;

static pose_group_t s_pose_groups[POSE_MAX_GROUPS];
static int    s_pose_group_n = 0;
static float  s_pose_fade = 0.5f;
static float *s_pose_sel = NULL;     /* per-part selector, size s_part_n */

/* part table (embedded in the v2 .l2d) */
static int      s_part_n = 0;
static char   (*s_part_id)[48] = NULL;   /* part ids */
static int     *s_part_off = NULL;       /* size s_part_n + 1, offsets into draws */
static uint16_t *s_part_draws = NULL;    /* drawable indices, grouped by part */
/* v4: Core cascades a part's opacity down the part tree, so a part that fades
 * out also fades the child parts it owns (e.g. mao's PartWandA is a child of
 * PartArmRA, so hiding that arm must hide the wand it holds). */
static int     *s_part_parent = NULL;    /* size s_part_n, -1 when no parent */
static int     *s_draw_part  = NULL;     /* size s_D, owner part of each drawable */
static float   *s_part_eff   = NULL;     /* size s_part_n, chain-folded opacity */
static int      s_last_load_rc = 0;      /* rc from the last hiyori_load_from() */
/* Byte length of the v2+ part table, measured during pass 1. The .l2d writer
 * emits it between the drawables and the global `totalVerts` word, so pass 2
 * must step over exactly this many bytes to reach the weight blob. */
static size_t   s_part_table_bytes = 0;

/* ---------------- helpers ---------------- */

/* Live2D buffers are also handed to `fread()`, so align them like the SDMMC
 * driver wants them. An aligned buffer can go straight to the SDMMC DMA engine;
 * a merely 4-byte aligned one makes `sdmmc_read_sectors()` split the transfer and
 * bounce every partial sector through a temporary buffer. */
#define L2D_ALLOC_ALIGN 128

static void *l2d_alloc(size_t n)
{
    void *p = heap_caps_aligned_alloc(L2D_ALLOC_ALIGN, n, MALLOC_CAP_SPIRAM);

    if (p == NULL) p = heap_caps_aligned_alloc(L2D_ALLOC_ALIGN, n, MALLOC_CAP_8BIT | MALLOC_CAP_INTERNAL);
    if (p == NULL) p = heap_caps_aligned_alloc(L2D_ALLOC_ALIGN, n, MALLOC_CAP_DEFAULT);
    if (p == NULL) {
        ESP_LOGE(TAG, "l2d_alloc(%u) failed (psram free %u, internal free %u)",
                 (unsigned)n,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    }
    return p;
}

/* Integer ceil/floor of a float without the libm calls. `ceilf()`/`floorf()`
 * cannot be inlined by GCC here because it cannot prove the argument is
 * in-range, so each of the dozen per-triangle edge conversions turned into a
 * real call plus a register save/restore around it. The two-step form below
 * compiles to a cvt + one predictable compare. Arguments are always finite
 * screen coordinates, so the float round-trip is exact for the compared
 * integer. */
static inline int l2d_ceil_i(float v)
{
    int i = (int)v;
    return ((float)i < v) ? i + 1 : i;
}

static inline int l2d_floor_i(float v)
{
    int i = (int)v;
    return ((float)i > v) ? i - 1 : i;
}

static inline uint16_t l2d_blend(uint16_t dst, uint16_t src, int a)
{
    if (a <= 0) return dst;
    if (a >= 255) return src;
    /* RGB565: work directly in 5-6-5 channels (no 8-bit unpack/repack). */
    uint32_t aa = (uint32_t)a;
    uint32_t sr = (src >> 11) & 31u, sg = (src >> 5) & 63u, sb = src & 31u;
    uint32_t dr = (dst >> 11) & 31u, dg = (dst >> 5) & 63u, db = dst & 31u;
    uint32_t r = (((sr - dr) * aa) >> 8) + dr;
    uint32_t g = (((sg - dg) * aa) >> 8) + dg;
    uint32_t b = (((sb - db) * aa) >> 8) + db;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

/* `always_inline` is not cosmetic here: without it GCC keeps `l2d_add` out of
 * line (the three clamps push its cost estimate over the threshold) and every
 * additive pixel pays a real call plus six register spills around it, because
 * the rasteriser has no spare registers to hand it. That made the additive
 * blend path several times slower per pixel than the normal one. */
static inline __attribute__((always_inline)) uint16_t
l2d_add(uint16_t dst, uint16_t src, int a)
{
    uint32_t aa = (uint32_t)a;
    uint32_t sr = (src >> 11) & 31u, sg = (src >> 5) & 63u, sb = src & 31u;
    uint32_t dr = (dst >> 11) & 31u, dg = (dst >> 5) & 63u, db = dst & 31u;
    /* Plain `if` clamps beat a hand-written branchless form here: RISC-V has no
     * conditional move, so the branchless version costs a select emulation per
     * channel, while these branches are almost never taken (additive highlights
     * only clip at the very top of the range). */
    uint32_t r = dr + ((sr * aa) >> 8); if (r > 31) r = 31;
    uint32_t g = dg + ((sg * aa) >> 8); if (g > 63) g = 63;
    uint32_t b = db + ((sb * aa) >> 8); if (b > 31) b = 31;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

/* Cubism "multiply" (blend mode 2): the source darkens the backdrop, scaled by
 * the source alpha so fully transparent texels leave the backdrop untouched. */
static inline uint16_t l2d_mul(uint16_t dst, uint16_t src, int a)
{
    if (a <= 0) return dst;
    int32_t aa = (int32_t)a;
    int32_t sr = (src >> 11) & 31, sg = (src >> 5) & 63, sb = src & 31;
    int32_t dr = (dst >> 11) & 31, dg = (dst >> 5) & 63, db = dst & 31;
    /* dst * src in the native 5-6-5 channel widths, lerped toward dst by alpha
     * so fully transparent texels leave the backdrop untouched. Both divisors
     * are compile-time constants, so -O2 already emits multiply-shift here. */
    int32_t r = dr + ((((dr * sr) / 31 - dr) * aa) >> 8);
    int32_t g = dg + ((((dg * sg) / 63 - dg) * aa) >> 8);
    int32_t b = db + ((((db * sb) / 31 - db) * aa) >> 8);
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static float l2d_rand(float lo, float hi)
{
    return lo + (hi - lo) * (float)rand() / (float)(RAND_MAX + 1.0);
}

/* map a drawable index to its mask-buffer slot (-1 if it is not a mask) */
static int mask_slot(int drawable_index)
{
    for (int k = 0; k < s_K; k++) {
        if (s_mask_drawable[k] == drawable_index) return k;
    }
    return -1;
}

/* binary blob reader. `end` is the first byte past the blob: the readers below
 * do not test it (that would cost a branch per field), but l2d_may_read() does
 * and it is called before every block of the .l2d parser, so a truncated or
 * foreign file is rejected instead of walked off the end of the buffer. */
typedef struct { const uint8_t *p; const uint8_t *end; } rd_t;
static int l2d_may_read(const rd_t *r, size_t n) { return r->p <= r->end && (size_t)(r->end - r->p) >= n; }
static uint32_t rd_u32(rd_t *r) { uint32_t v; memcpy(&v, r->p, 4); r->p += 4; return v; }
static int32_t  rd_i32(rd_t *r) { int32_t v;  memcpy(&v, r->p, 4); r->p += 4; return v; }
static uint16_t rd_u16(rd_t *r) { uint16_t v; memcpy(&v, r->p, 2); r->p += 2; return v; }
static int16_t  rd_i16(rd_t *r) { int16_t v;  memcpy(&v, r->p, 2); r->p += 2; return v; }
static float    rd_f32(rd_t *r) { float v;    memcpy(&v, r->p, 4); r->p += 4; return v; }

/* ---------------- model loading ---------------- */

static void hiyori_motion_unload(void);
static BaseType_t hiyori_create_task(TaskFunction_t task, const char *name,
                                     uint32_t stack_size, void *arg,
                                     TaskHandle_t *handle, BaseType_t core,
                                     UBaseType_t prio);

/* Free everything allocated by hiyori_load_from so a model can be reloaded
 * without leaking PSRAM. Safe to call when nothing is loaded. */
static void hiyori_unload(void)
{
    hiyori_motion_unload();
    free(s_pmin); free(s_pmax); free(s_pdef); free(s_pprobe);
    free(s_draw);
    free(s_draw_op);
    free(s_draw_op_param); free(s_draw_op_cp); free(s_draw_op255);
    free(s_base); free(s_uv); free(s_pos); free(s_sx); free(s_sy); free(s_idx);
    free(s_w_off);
    free(s_w_vert); free(s_w_dx); free(s_w_dy);
    free(s_w_nk); free(s_w_koff); free(s_w_dqoff); free(s_w_key); free(s_w_dq);
    free(s_order);
    free(s_part_id); free(s_part_off); free(s_part_draws); free(s_pose_sel);
    free(s_part_parent); free(s_draw_part); free(s_part_eff);
    s_part_id = NULL; s_part_off = NULL; s_part_draws = NULL; s_pose_sel = NULL;
    s_part_parent = NULL; s_draw_part = NULL; s_part_eff = NULL;
    s_part_n = 0;
    s_pose_group_n = 0;
    for (int k = 0; k < MAX_MASKS; k++) { free(s_mask_buf[k]); s_mask_buf[k] = NULL; }
    for (int t = 0; t < MAX_TEX; t++) { free(s_tex[t]); s_tex[t] = NULL; }

    s_pmin = s_pmax = s_pdef = s_pprobe = NULL;
    s_v3 = 0;
    s_v5 = 0;
    s_draw = NULL;
    s_draw_op = NULL;
    s_draw_op_param = NULL;
    s_draw_op_cp = NULL;
    s_draw_op255 = NULL;
    s_base = s_uv = s_pos = s_sx = s_sy = NULL;
    s_idx = NULL;
    s_w_off = NULL;
    s_w_vert = NULL;
    s_w_dx = NULL;
    s_w_dy = NULL;
    s_w_nk = NULL;
    s_w_koff = NULL;
    s_w_dqoff = NULL;
    s_w_key = NULL;
    s_w_dq = NULL;
    s_order = NULL;

    s_P = 0; s_D = 0; s_totalVerts = 0; s_w_entries = 0;
    s_part_table_bytes = 0;
    s_K = 0; s_tex_count = 1;

    free(s_mask_users);
    s_mask_users = NULL;
    for (int k = 0; k <= MAX_MASKS; k++) s_mask_ubase[k] = 0;

    s_p_anglex = s_p_angley = s_p_anglez = -1;
    s_p_breath = s_p_eyel = s_p_eyer = -1;
    s_p_bodyx = s_p_bodyy = s_p_bodyz = -1;
    s_p_arml = s_p_armr = -1;
    s_p_mouth_open = s_p_eyeballx = s_p_eyebally = -1;
    s_p_ahoge = -1;
    s_pose_n = 0;
}

/* Read a whole file into PSRAM. Returns NULL on any error. */
static uint8_t *l2d_read_file(const char *path, size_t *out_len)
{
    /* 每次整文件读都登记一次「/sdcard 读者」。模型切换会连着读 7 个文件，
     * USB 交接任务只可能在两次读之间插进来（下一次 acquire 失败 → 返回
     * NULL → 上层优雅回退到内置模型），绝不会在读的中途把 FAT 卷拆掉 ——
     * 那正是「插 Type-C 无限重启」的成因。 */
    if (!l2d_port_sd_acquire()) {
        ESP_LOGW(TAG, "SD busy (USB host), skip read: %s", path);
        return NULL;
    }
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        ESP_LOGW(TAG, "read failed: fopen(%s) errno=%d", path, errno);
        l2d_port_sd_release();
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        ESP_LOGW(TAG, "read failed: fseek(%s) errno=%d", path, errno);
        fclose(f); l2d_port_sd_release();
        return NULL;
    }
    long sz = ftell(f);
    if (sz <= 0) {
        ESP_LOGW(TAG, "read failed: ftell(%s) = %ld", path, sz);
        fclose(f); l2d_port_sd_release();
        return NULL;
    }
    rewind(f);
    uint8_t *buf = (uint8_t *)l2d_alloc((size_t)sz);
    if (buf == NULL) {
        ESP_LOGW(TAG, "read failed: alloc %ld bytes for %s", sz, path);
        fclose(f); l2d_port_sd_release();
        return NULL;
    }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    l2d_port_sd_release();
    if (rd != (size_t)sz) {
        /* 短读几乎总是 SD 层读块失败：内部 DMA 堆不足时
         * sdmmc_read_sectors() 会静默失败，FATFS 只看到一次坏读。 */
        ESP_LOGW(TAG, "read failed: short read %u/%ld bytes from %s",
                 (unsigned)rd, sz, path);
        free(buf);
        return NULL;
    }
    if (out_len != NULL) *out_len = (size_t)sz;
    return buf;
}

/* Compare a model parameter id (e.g. "PARAM_ANGLE_X" or "ParamAngleX") against
 * a canonical Cubism name, ignoring case and underscores. Some models (like the
 * third-party haru_ja) use UPPERCASE ids with underscores. */
static int l2d_param_is(const char *id, const char *name)
{
    for (;;) {
        while (*id == '_') id++;
        while (*name == '_') name++;
        if (*id == '\0' || *name == '\0') break;
        char a = *id, b = *name;
        if (a >= 'a' && a <= 'z') a -= 'a' - 'A';
        if (b >= 'a' && b <= 'z') b -= 'a' - 'A';
        if (a != b) return 0;
        id++; name++;
    }
    while (*id == '_') id++;
    while (*name == '_') name++;
    return (*id == '\0' && *name == '\0');
}

/* Case/underscore-insensitive PREFIX match. Used to register pose parameters
 * whose names vary between models, e.g. "ParamArm" matches "ParamArmLA",
 * "ParamArmLA01", "ParamArmLB02", ... */
static int l2d_param_prefix(const char *id, const char *prefix)
{
    for (;;) {
        while (*id == '_') id++;
        while (*prefix == '_') prefix++;
        if (*prefix == '\0') return 1;   /* consumed the whole prefix */
        if (*id == '\0') return 0;
        char a = *id, b = *prefix;
        if (a >= 'a' && a <= 'z') a -= 'a' - 'A';
        if (b >= 'a' && b <= 'z') b -= 'a' - 'A';
        if (a != b) return 0;
        id++; prefix++;
    }
}

/* ---------------- CubismPose, runtime ---------------- */

/* CubismPose::Reset — run once at load, before any motion curve. Every group
 * shows its first member; nothing else may be visible. */
static void pose_reset(void)
{
    for (int g = 0; g < s_pose_group_n; g++) {
        pose_group_t *gr = &s_pose_groups[g];
        for (int m = 0; m < gr->count; m++) {
            gr->members[m].opacity = (m == 0) ? 1.0f : 0.0f;
        }
    }
}

/* CubismPose::DoFade — elect the first member whose selector is set. */
static void pose_do_fade(pose_group_t *gr, const float *vals, float dt)
{
    int visible = -1;
    float new_opacity = 1.0f;

    for (int m = 0; m < gr->count; m++) {
        float sel = 0.0f;
        pose_member_t *mem = &gr->members[m];
        if (mem->kind == POSE_KIND_PART) {
            sel = (s_pose_sel != NULL && mem->index >= 0 && mem->index < s_part_n)
                      ? s_pose_sel[mem->index] : 0.0f;
        } else {
            sel = (vals != NULL && mem->index >= 0 && mem->index < s_P)
                      ? vals[mem->index] : 0.0f;
        }
        if (sel <= POSE_EPSILON) continue;
        if (visible >= 0) break;               /* first visible wins */
        visible = m;
        if (s_pose_fade == 0.0f) { new_opacity = 1.0f; continue; }
        new_opacity = mem->opacity + dt / s_pose_fade;
        if (new_opacity > 1.0f) new_opacity = 1.0f;
    }
    if (visible < 0) { visible = 0; new_opacity = 1.0f; }

    for (int m = 0; m < gr->count; m++) {
        pose_member_t *mem = &gr->members[m];
        if (m == visible) { mem->opacity = new_opacity; continue; }
        float opacity = mem->opacity;
        float a1;
        if (new_opacity < POSE_PHI) {
            a1 = new_opacity * (POSE_PHI - 1.0f) / POSE_PHI + 1.0f;
        } else {
            a1 = (1.0f - new_opacity) * POSE_PHI / (1.0f - POSE_PHI);
        }
        float back = (1.0f - a1) * (1.0f - new_opacity);
        if (back > POSE_BACK_OPACITY_THRESHOLD) {
            a1 = 1.0f - POSE_BACK_OPACITY_THRESHOLD / (1.0f - new_opacity);
        }
        if (opacity > a1) opacity = a1;
        mem->opacity = opacity;
    }
}

/* CubismPose::UpdateParameters — fade every group, then fold the elected part
 * opacities into per-drawable opacity (CopyPartOpacities). Runs after the
 * motion curves and before deforming, matching CubismUpdateOrder_Pose.
 *
 * A drawable that is itself a clip mask is never hidden: the rasteriser draws
 * masks regardless of opacity, so zeroing one would punch a hole in whatever
 * it masks rather than hide the part. */
static void pose_apply_part_chain(void);

static void pose_update(const float *vals, float dt)
{
    if (s_pose_group_n == 0) return;
    if (dt < 0.0f) dt = 0.0f;
    for (int g = 0; g < s_pose_group_n; g++) pose_do_fade(&s_pose_groups[g], vals, dt);
    pose_apply_part_chain();
}

/* Cubism Core cascades a part's opacity down the part tree: a drawable's final
 * opacity is its own static opacity times the product of the opacities of its
 * owning part and every ancestor part. The pose machine elects one member per
 * group, so folding only the elected part is not enough - mao's PartWandA is a
 * child of PartArmRA, and hiding that arm must hide the wand it holds.
 *
 * Masks are excluded: the firmware rasterises a mask no matter its opacity, so
 * zeroing a mask drawable digs a hole instead of hiding the part. */
static void pose_apply_part_chain(void)
{
    if (s_part_eff == NULL || s_draw_part == NULL) {
        /* no chain data (pre-v4 file): keep the single-level behaviour */
        for (int g = 0; g < s_pose_group_n; g++) {
            pose_group_t *gr = &s_pose_groups[g];
            for (int m = 0; m < gr->count; m++) {
                pose_member_t *mem = &gr->members[m];
                if (mem->kind != POSE_KIND_PART) continue;
                float op = mem->opacity;
                if (op >= 1.0f) continue;
                if (mem->index < 0 || mem->index >= s_part_n) continue;
                for (int e = s_part_off[mem->index]; e < s_part_off[mem->index + 1]; e++) {
                    int d = s_part_draws[e];
                    if (d < 0 || d >= s_D) continue;
                    if (s_draw[d].is_mask) continue;
                    s_draw_op[d] *= op;
                }
            }
        }
        return;
    }

    /* own opacity of each part: the elected member's value, 1.0 elsewhere.
     * This array is never mutated below, so resolving a chain against it can
     * never double-count an ancestor that was already resolved. */
    for (int pt = 0; pt < s_part_n; pt++) s_part_eff[pt] = 1.0f;
    for (int g = 0; g < s_pose_group_n; g++) {
        pose_group_t *gr = &s_pose_groups[g];
        for (int m = 0; m < gr->count; m++) {
            pose_member_t *mem = &gr->members[m];
            if (mem->kind != POSE_KIND_PART) continue;
            if (mem->index < 0 || mem->index >= s_part_n) continue;
            s_part_eff[mem->index] *= mem->opacity;
        }
    }

    /* effective[pt] = own[pt] * own[parent] * own[grandparent] * ... Walking the
     * chain explicitly walks the whole chain regardless of part ordering. A
     * part with no parent and own opacity 1 cannot be affected by anyone, so
     * only that case may skip the walk: own == 1 says nothing about the
     * ancestors (mao's PartWandA is fully opaque while PartArmRA, its parent,
     * is hidden). */
    for (int pt = 0; pt < s_part_n; pt++) {
        int par = s_part_parent[pt];
        if (par < 0 && s_part_eff[pt] >= 1.0f) continue;
        float e = s_part_eff[pt];
        for (int guard = 0; par >= 0 && par < s_part_n && guard < 64; guard++) {
            e *= s_part_eff[par];
            par = s_part_parent[par];
        }
        if (e >= 1.0f) continue;
        for (int d = 0; d < s_D; d++) {
            if (s_draw_part[d] != pt) continue;
            if (s_draw[d].is_mask) continue;
            s_draw_op[d] *= e;
        }
    }
}

/* Read the part -> drawable table that bake_moc3.c embeds in a v2 .l2d.
 * v4 appends each part's parent part index, which the pose fold needs because
 * Core cascades part opacity down the part tree. `p` points just past the
 * drawable section; returns 0 on success. */
static int part_table_load(const uint8_t *p, const uint8_t *end, int has_parents,
                           size_t *consumed)
{
    s_part_n = 0;
    if (consumed != NULL) *consumed = 0;
    if ((size_t)(end - p) < 4) return -1;
    uint32_t nparts;
    memcpy(&nparts, p, 4); p += 4;
    if (nparts == 0 || nparts > 4096) {
        if (nparts == 0) {
            if (consumed != NULL) *consumed = 4;
            return 0;
        }
        return -1;
    }

    /* pass 1: sizes only */
    int total = 0;
    const uint8_t *q = p;
    for (uint32_t i = 0; i < nparts; i++) {
        if ((size_t)(end - q) < 2) return -1;
        uint16_t n; memcpy(&n, q, 2); q += 2;
        q += n;
        if ((size_t)(end - q) < 4) return -1;
        uint32_t cnt; memcpy(&cnt, q, 4); q += 4;
        q += (size_t)cnt * 4;
        if (has_parents) q += 4;
        if (q > end) return -1;
        total += (int)cnt;
    }
    /* pass 1's cursor q now sits exactly at the end of the part table (it
     * walked from `p` across every part, parent edge included), so its
     * displacement is the byte count the caller must skip. */
    if (consumed != NULL) *consumed = (size_t)(q - p) + 4;
    s_part_id    = (char(*)[48])malloc(sizeof(char[48]) * nparts);
    s_part_off   = (int *)malloc(sizeof(int) * (nparts + 1));
    s_part_draws = (uint16_t *)malloc(sizeof(uint16_t) * (total > 0 ? total : 1));
    s_part_parent = (int *)malloc(sizeof(int) * nparts);
    if (!s_part_id || !s_part_off || !s_part_draws || !s_part_parent) {
        free(s_part_id); free(s_part_off); free(s_part_draws); free(s_part_parent);
        s_part_id = NULL; s_part_off = NULL; s_part_draws = NULL; s_part_parent = NULL;
        return -2;
    }

    /* pass 2: fill */
    int w = 0;
    q = p;
    for (uint32_t i = 0; i < nparts; i++) {
        uint16_t n; memcpy(&n, q, 2); q += 2;
        if (n >= 48) n = 47;
        memcpy(s_part_id[i], q, n); s_part_id[i][n] = 0; q += n;
        uint32_t cnt; memcpy(&cnt, q, 4); q += 4;
        s_part_off[i] = w;
        for (uint32_t k = 0; k < cnt; k++) {
            uint32_t d; memcpy(&d, q, 4); q += 4;
            if (d < 0x10000u) s_part_draws[w++] = (uint16_t)d;
            else w++;
        }
        s_part_parent[i] = -1;
        if (has_parents) {
            int pp; memcpy(&pp, q, 4); q += 4;
            if (pp >= 0 && pp < (int)nparts) s_part_parent[i] = pp;
        }
    }
    s_part_off[nparts] = total;
    s_part_n = (int)nparts;

    /* drawable -> owning part, so the fold can walk a drawable's part chain */
    if (s_D > 0) {
        s_draw_part = (int *)malloc(sizeof(int) * (size_t)s_D);
        s_part_eff  = (float *)malloc(sizeof(float) * (size_t)s_part_n);
    }
    if (s_draw_part == NULL || s_part_eff == NULL) {
        ESP_LOGW(TAG, "part chain buffers unavailable; falling back to flat fold");
    } else {
        for (int d = 0; d < s_D; d++) s_draw_part[d] = -1;
        for (int pt = 0; pt < s_part_n; pt++) {
            for (int e = s_part_off[pt]; e < s_part_off[pt + 1]; e++) {
                int d = s_part_draws[e];
                if (d >= 0 && d < s_D) s_draw_part[d] = pt;
            }
        }
    }

    s_pose_sel = (float *)malloc(sizeof(float) * s_part_n);
    if (s_pose_sel != NULL) memset(s_pose_sel, 0, sizeof(float) * s_part_n);
    ESP_LOGI(TAG, "parts: %d (%d drawables mapped, chain %s)",
             s_part_n, total, has_parents ? "on" : "off");
    return 0;
}

/* Load the CubismPose group table that bake_motion.py embeds at the start
 * of a v2 .motion file. `words` holds POSE_TABLE_ENTRIES u32 values. */
static void pose_load_table(const uint32_t *words)
{
    s_pose_group_n = 0;
    s_pose_fade = 0.5f;
    for (int g = 0; g < POSE_MAX_GROUPS; g++) {
        const uint32_t *base = words + g * POSE_STRIDE;
        int count = (int)base[0];
        if (count == 0) continue;
        if (count > POSE_MAX_MEMBERS) count = POSE_MAX_MEMBERS;
        float fade;
        memcpy(&fade, &base[POSE_FADE_OFFSET], 4);
        if (fade >= 0.0f) s_pose_fade = fade;
        pose_group_t *gr = &s_pose_groups[s_pose_group_n];
        gr->count = count;
        for (int m = 0; m < count; m++) {
            gr->members[m].kind  = (int)base[1 + m];
            gr->members[m].index = (int)base[1 + POSE_MAX_MEMBERS + m];
            gr->members[m].opacity = 1.0f;
        }
        s_pose_group_n++;
    }
    pose_reset();
}

/* Recompute the model -> screen transform from the nominal canvas and the
 * user's scale / offset configuration. Called at load and whenever the config
 * panel changes the scale or offset.
 *
 * CubismModelMatrix.cpp does `SetHeight(2.0f)` on the model's *nominal* size
 * and then fits that, so the zoom is fixed for the model's whole lifetime. This
 * implementation used to fit the visible vertex bounding box instead, which
 * re-derived the zoom from whatever happened to be on screen that frame. */
static void hiyori_update_transform(void)
{
    float cw = (s_ppu > 0.0f) ? s_canvas_w / s_ppu : 0.0f;
    float ch = (s_ppu > 0.0f) ? s_canvas_h / s_ppu : 0.0f;
    if (cw <= 0.0f || ch <= 0.0f) {
        /* pre-v2 bake: no canvas info, fall back to the visible bounds */
        cw = s_xmax - s_xmin;
        ch = s_ymax - s_ymin;
    }
    float base = (cw > 0.0f && ch > 0.0f)
                     ? fminf((float)RB_W / cw, (float)RB_H / ch) : 1.0f;
    s_scale = base * s_cfg_scale;
    /* the canvas origin *is* the model origin, so anchor there: the visible
     * bounds drift every frame and made the character jump around. */
    s_ox = RB_W * 0.5f + s_cfg_offset_x * (float)RB_W;
    s_oy = RB_H * 0.5f - s_cfg_offset_y * (float)RB_H;
}

/* Does this motion actually animate a parameter? A curve with fewer than two
 * samples, or with every sample identical, holds one value for the whole clip.
 * Part-selector (target 1) and drawable-opacity (target 2) curves do not count:
 * a motion built only from those never writes a parameter, so replaying it as
 * the idle would leave the model visually frozen even though "something
 * changed". Requiring a varying target-0 curve is what makes idle_ok mean
 * "this replay visibly moves the model". */
static int hiyori_motion_varies(const hiyori_motion_t *m)
{
    if (m == NULL || m->curves == NULL) return 0;
    for (int c = 0; c < m->curve_count; c++) {
        const hiyori_motion_curve_t *cv = &m->curves[c];
        if (cv->target != 0) continue;             /* not a parameter */
        if (cv->count < 2 || cv->samples == NULL) continue;
        for (uint32_t k = 1; k < cv->count; k++) {
            if (fabsf(cv->samples[k] - cv->samples[0]) > 1e-3f) return 1;
        }
    }
    return 0;
}

/* Count the parameter (target 0) curves in a motion, for the load log. */
static int hiyori_motion_param_curves(const hiyori_motion_t *m)
{
    int n = 0;
    if (m == NULL || m->curves == NULL) return 0;
    for (int c = 0; c < m->curve_count; c++) if (m->curves[c].target == 0) n++;
    return n;
}

/* How many parameters the baked idle really drives, for the load log. A model
 * that reports 0 here is exactly the case the selective overlay exists for. */
static int hiyori_motion_drv_count(void)
{
    int n = 0;
    for (int i = 0; i < s_motion_drv_n; i++) if (s_motion_drv[i]) n++;
    return n;
}

/* Free the baked motions (if any). Safe to call when nothing is loaded. */
static void hiyori_motion_unload(void)
{
    if (s_motions != NULL) {
        for (int m = 0; m < s_motion_count; m++) {
            for (int c = 0; c < s_motions[m].curve_count; c++) {
                free(s_motions[m].curves[c].samples);
            }
            free(s_motions[m].curves);
        }
        free(s_motions);
        s_motions = NULL;
    }
    s_motion_count = 0;
    s_motion_active = -1;
    s_motion_start = 0.0f;
    s_motion_idle_ok = 0;
    s_tap_n = 0;
    s_tap_next = 0;
    free(s_motion_drv);
    s_motion_drv = NULL;
    s_motion_drv_n = 0;
    s_eval_only = NULL;
    s_eval_skip_params = 0;
}

/* Load a baked motion blob produced by tools/bake_motion.py. Format:
 *   u32 magic ("L2DM"), u32 version, u32 motion_count,
 *   u32 pose_table[MOTION_POSE_ENTRIES], then per motion:
 *   f32 duration, u32 loop, u32 curve_count, then per curve:
 *   u8 target, u32 index, u32 sample_count, f32 samples[].
 *
 * Version 3 inserts a fixed-size sound table between the pose table and the
 * first motion: u8 sound_table[64][48], NUL-padded, one WAV basename per motion
 * (empty = the motion has no voice). Versions 1 and 2 are still accepted and
 * simply load with no voice.
 *
 * Curves come in three target classes:
 *   0 parameter value   (target = parameter index)
 *   1 part selector     (target = part index; feeds CubismPose)
 *   2 drawable opacity  (target = drawable index)
 *
 * Version 1 blobs (no version word, no pose table) are still accepted; they
 * cannot express part switching. */
static int hiyori_motion_load(const uint8_t *m, size_t len)
{
    hiyori_motion_unload();
    if (m == NULL || len < 8) return -1;

    const uint8_t *p = m;
    uint32_t magic, motion_count, version;
    memcpy(&magic, p, 4); p += 4;
    if (magic != 0x4D44324Cu) return -1;
    /* v2/v3 layout is magic, version, motion_count, pose_table[...]; the
     * original v1 layout was magic, motion_count with no version word. The
     * second word therefore disambiguates: 2 or 3 means v2/v3, anything else
     * is a v1 motion count. (The previous code read motion_count from the
     * version slot and then tried to read a version from the pose table /
     * first motion, so every v2 blob failed to load and pose switching never
     * ran.) */
    memcpy(&version, p, 4); p += 4;
    if (version == 2 || version == 3) {
        memcpy(&motion_count, p, 4); p += 4;
    } else {
        motion_count = version;
        version = 1;
    }
    if (motion_count == 0 || motion_count > 64) return -1;

    if (version >= 2) {
        if ((size_t)(p - m) + MOTION_POSE_ENTRIES * 4 > len) return -1;
        pose_load_table((const uint32_t *)p);
        p += MOTION_POSE_ENTRIES * 4;
    } else {
        s_pose_group_n = 0;
    }

    if (version >= 3) {
        /* Motion sound-clip table: skipped, this demo plays no audio. */
        size_t tbl = (size_t)MOTION_SOUND_ENTRIES * MOTION_SOUND_NAME_MAX;
        if ((size_t)(p - m) + tbl > len) return -1;
        p += tbl;
    }

    hiyori_motion_t *motions = (hiyori_motion_t *)calloc((size_t)motion_count, sizeof(hiyori_motion_t));
    if (motions == NULL) return -2;

    int ok = 1;
    for (uint32_t mi = 0; mi < motion_count && ok; mi++) {
        if ((size_t)(p - m) + 12 > len) { ok = 0; break; }
        float duration;
        uint32_t loop, curve_count;
        memcpy(&duration, p, 4); p += 4;
        memcpy(&loop, p, 4); p += 4;
        memcpy(&curve_count, p, 4); p += 4;
        if (duration <= 0.0f || curve_count == 0 || curve_count > 4096) { ok = 0; break; }

        hiyori_motion_curve_t *curves =
            (hiyori_motion_curve_t *)calloc((size_t)curve_count, sizeof(hiyori_motion_curve_t));
        if (curves == NULL) { ok = 0; break; }

        for (uint32_t c = 0; c < curve_count; c++) {
            if ((size_t)(p - m) + 9 > len) { ok = 0; break; }
            uint8_t target = p[0]; p += 1;
            uint32_t index, sc;
            memcpy(&index, p, 4); p += 4;
            memcpy(&sc, p, 4); p += 4;
            if (sc == 0 || sc > 65536 || (size_t)(p - m) + sc * 4 > len) { ok = 0; break; }
            float *samples = (float *)l2d_alloc((size_t)sc * sizeof(float));
            if (samples == NULL) { ok = 0; break; }
            memcpy(samples, p, (size_t)sc * 4);
            p += sc * 4;
            curves[c].target = target;
            curves[c].index = index;
            curves[c].count = sc;
            curves[c].samples = samples;
        }

        if (!ok) {
            for (uint32_t c = 0; c < curve_count; c++) free(curves[c].samples);
            free(curves);
            break;
        }

        motions[mi].duration = duration;
        motions[mi].loop = (int)loop;
        motions[mi].curve_count = (int)curve_count;
        motions[mi].curves = curves;
    }

    if (!ok) {
        for (uint32_t mi = 0; mi < motion_count; mi++) {
            if (motions[mi].curves != NULL) {
                for (int c = 0; c < motions[mi].curve_count; c++) free(motions[mi].curves[c].samples);
                free(motions[mi].curves);
            }
        }
        free(motions);
        return -2;
    }

    s_motions = motions;
    s_motion_count = (int)motion_count;
    s_motion_active = -1;
    s_motion_start = 0.0f;
    s_motion_timer = l2d_rand(8.0f, 16.0f);

    /* Only trust the baked idle when it really varies: a single-sample curve or
     * a curve whose samples are all equal holds one pose forever, which looks
     * exactly like "the model stopped moving". */
    s_motion_idle_ok = hiyori_motion_varies(&motions[0]);

    /* Mark which parameters the baked idle drives, so the procedural idle can
     * fill in the rest instead of being skipped wholesale. A baked idle that
     * only touches a few parameters (or none this model exposes) then still
     * leaves the model visibly breathing and swaying.
     *
     * Only *varying* curves count: a curve whose samples are all equal holds one
     * value forever, so letting it win would pin that parameter and freeze the
     * very motion the procedural idle is there to provide. */
    free(s_motion_drv);
    s_motion_drv = NULL;
    s_motion_drv_n = 0;
    if (s_P > 0) {
        uint8_t *drv = (uint8_t *)calloc((size_t)s_P, 1);
        if (drv != NULL) {
            for (int c = 0; c < motions[0].curve_count; c++) {
                const hiyori_motion_curve_t *cv = &motions[0].curves[c];
                if (cv->target != 0) continue;
                if (cv->count < 2 || cv->samples == NULL) continue;
                int varies = 0;
                for (uint32_t k = 1; k < cv->count; k++) {
                    if (fabsf(cv->samples[k] - cv->samples[0]) > 1e-3f) { varies = 1; break; }
                }
                if (!varies) continue;
                int p = (int)cv->index;
                if (p < 0 || p >= s_P) continue;
                /* Never let the baked idle win on the parameters the procedural
                 * idle owns. A baked head-sway curve is often authored with a
                 * tiny amplitude (a degree or two on a ±30 range), so letting
                 * it override the procedural swing made the model look frozen
                 * even though "something was driving". Blink and breath are
                 * procedural for the same reason: they are the motion that
                 * guarantees the character is visibly alive. */
                if (p == s_p_anglex || p == s_p_angley || p == s_p_anglez ||
                    p == s_p_eyel || p == s_p_eyer || p == s_p_breath) continue;
                drv[p] = 1;
            }
            s_motion_drv = drv;
            s_motion_drv_n = s_P;
        }
    }

    /* Collect the motions a touch tap is allowed to play.
     *
     * The baker drops the motion group names, so the only signal left is the
     * duration. Rank every non-idle motion shortest first and keep the ones that
     * are at most half the idle length — for hiyori_free that is exactly the two
     * Tap clips (1.6 s / 1.9 s) and it rejects the 4.2 s Flick clips and the
     * 5.9 s / 8.6 s idle clips that the baker also marks as looping. When no
     * motion is that short, relax to "shorter than the idle" so a model whose
     * reaction clips are all long still gets a tap set. */
    s_tap_n = 0;
    s_tap_next = 0;
    float limit = motions[0].duration * 0.5f;
    for (int pass = 0; pass < 2 && s_tap_n == 0; pass++) {
        if (pass == 1) limit = motions[0].duration;
        for (int i = 1; i < s_motion_count; i++) {
            if (motions[i].duration >= limit) continue;
            int at = s_tap_n;
            while (at > 0 && motions[s_tap_pick[at - 1]].duration > motions[i].duration) {
                if (at < MOTION_TAP_MAX) s_tap_pick[at] = s_tap_pick[at - 1];
                at--;
            }
            if (at < MOTION_TAP_MAX) s_tap_pick[at] = i;
            if (s_tap_n < MOTION_TAP_MAX) s_tap_n++;
        }
    }

    ESP_LOGI(TAG, "motion: %d motion(s), idle=%.2fs, v%u, pose_groups=%d, tap=%d, idle_ok=%d, pcurves=%d/%d, drv=%d/%d",
             (int)motion_count, (double)motions[0].duration,
             (unsigned)version, s_pose_group_n, s_tap_n,
             s_motion_idle_ok,
             hiyori_motion_param_curves(&motions[0]), motions[0].curve_count,
             hiyori_motion_drv_count(), s_P);
    return 0;
}

/* Play a tap motion. Returns 1 on success.
 *
 * `t` is the SCALED motion time (s_time * s_cfg_speed), matching the clock the
 * motion layer advances on in hiyori_motion_eval(), so the clip's progress is
 * measured against the same origin.
 *
 * The picks are restricted to s_tap_pick[], which holds the shortest non-idle
 * motions, because every motion this model bakes is flagged looping and the
 * long ones are more idle clips — picking those at random made a tap look like
 * "stuck in the wrong animation". */
static int hiyori_motion_play_tap(float t)
{
    if (s_motion_count <= 1) return 0;
    int pick = -1;
    if (s_tap_n > 0) {
        /* round-robin over the short motions: consecutive taps stay distinct */
        if (s_tap_next >= s_tap_n) s_tap_next = 0;
        pick = s_tap_pick[s_tap_next++];
        if (pick < 1 || pick >= s_motion_count) pick = -1;
    }
    if (pick < 0) pick = 1 + (rand() % (s_motion_count - 1));
    /* Re-tapping while a tap is playing is allowed: it just switches clip. */
    s_motion_active = pick;
    s_motion_start = t;
    return 1;
}

static int hiyori_load_from(const uint8_t *l2d, size_t l2d_len,
                            const uint8_t *tex0_rgb, const uint8_t *tex0_alpha,
                            size_t tex0_rgb_len,
                            const uint8_t *tex1_rgb, const uint8_t *tex1_alpha,
                            const uint8_t *tex2_rgb, const uint8_t *tex2_alpha,
                            int has_tex1, int has_tex2)
{
    if (l2d == NULL || l2d_len < 8) return -1;

    /* Validate the header BEFORE tearing the current model down: hiyori_unload()
     * frees everything, so a rejected file used to leave the renderer with null
     * buffers while hiyori_apply_switch() still cleared s_no_model. A corrupt
     * model on the SD card then crashed the render task instead of falling back
     * to the embedded one. */
    {
        uint32_t m, v;
        memcpy(&m, l2d + 0, 4);
        memcpy(&v, l2d + 4, 4);
        if (m != 0x3144324Cu) {
            ESP_LOGE(TAG, "not a .l2d file (magic %08x)", (unsigned)m);
            return -3;
        }
        if (v < 2 || v > 5) {
            ESP_LOGE(TAG, "unsupported .l2d version %u (need 2..5)", (unsigned)v);
            return -3;
        }
        if (l2d_len < 16) {
            ESP_LOGE(TAG, ".l2d truncated header (%u bytes)", (unsigned)l2d_len);
            return -3;
        }
    }

    hiyori_unload();

    /* Derive the atlas edge length from the page-0 RGB565 byte count so models
     * exported at 256/512/1024 all load with the same firmware. */
    {
        float szf = sqrtf((float)tex0_rgb_len * 0.5f);
        int sz = (int)(szf + 0.5f);
        if (sz != 256 && sz != 512 && sz != 1024) {
            ESP_LOGE(TAG, "bad texture size: %u bytes => %d (want 256/512/1024)",
                     (unsigned)tex0_rgb_len, sz);
            return -1;
        }
        s_tex_sz = sz;
    }

    const uint8_t *p = l2d;
    const uint8_t *l2d_end = l2d + l2d_len;
    rd_t r = { p, l2d_end };
    uint32_t magic = rd_u32(&r);
    if (magic != 0x3144324Cu) return -1;
    uint32_t l2d_version = rd_u32(&r); /* 2 = part table, 3 = + probe/opacity, 5 = multi-keyform */
    s_v3 = (l2d_version >= 3);
    s_v5 = (l2d_version >= 5);
    if (l2d_version > 5) {
        ESP_LOGW(TAG, "l2d version %u is newer than supported (5)", (unsigned)l2d_version);
    }

    s_P = (int)rd_u32(&r);
    if (s_P < 1 || s_P > 512) {
        ESP_LOGE(TAG, "bad parameter count %d", s_P);
        return -4;
    }
    ESP_LOGI(TAG, "l2d load: ver=%u P=%d texsz=%d l2d_len=%u",
             (unsigned)l2d_version, s_P, s_tex_sz, (unsigned)l2d_len);
    s_pmin  = (float *)malloc(sizeof(float) * s_P);
    s_pmax  = (float *)malloc(sizeof(float) * s_P);
    s_pdef  = (float *)malloc(sizeof(float) * s_P);
    s_pprobe = (float *)malloc(sizeof(float) * s_P);
    if (!s_pmin || !s_pmax || !s_pdef || !s_pprobe) return -2;

    /* Register the parameters the procedural idle is allowed to drive (body
     * angle, eyeballs, mouth-open, ahoge). Arms/shoulders/bust are deliberately
     * excluded — see the filter inside the loop below: the arms are owned by
     * the CubismPose machine, and writing them here is what used to make
     * several arm variants draw at once. */
    s_pose_n = 0;

    for (int i = 0; i < s_P; i++) {
        if (!l2d_may_read(&r, 2 + 16)) {
            ESP_LOGE(TAG, ".l2d truncated in parameter %d/%d", i, s_P);
            return -4;
        }
        uint16_t n_len = rd_u16(&r);
        if (!l2d_may_read(&r, (size_t)n_len + 16)) {
            ESP_LOGE(TAG, ".l2d truncated in parameter %d/%d", i, s_P);
            return -4;
        }
        char id[48];
        uint16_t n = (n_len >= sizeof(id)) ? sizeof(id) - 1 : n_len;
        memcpy(id, r.p, n); id[n] = 0;
        /* The writer emits an arbitrary-length id, not the clamped one, so the
         * cursor must advance by the declared length or pass 2 desyncs. */
        r.p += n_len;
        s_pmin[i] = rd_f32(&r);
        s_pmax[i] = rd_f32(&r);
        s_pdef[i] = rd_f32(&r);
        if (l2d_version >= 3) {
            /* v3/v4 record the in-range value the baker probed for its
             * deformation deltas; the runtime rescales by it. v1/v2 always
             * probed at a literal 1.0 (Core clamps it into range).
             * v5 reuses the same slot for the parameter's int16 quantum. */
            s_pprobe[i] = rd_f32(&r);
        } else {
            float q = s_pmin[i] > 1.0f ? s_pmin[i] : 1.0f;
            s_pprobe[i] = q < s_pmax[i] ? q : s_pmax[i];
        }

        if      (l2d_param_is(id, "ParamAngleX"))     s_p_anglex = i;
        else if (l2d_param_is(id, "ParamAngleY"))     s_p_angley = i;
        else if (l2d_param_is(id, "ParamAngleZ"))     s_p_anglez = i;
        else if (l2d_param_is(id, "ParamBreath"))     s_p_breath = i;
        else if (l2d_param_is(id, "ParamEyeLOpen"))   s_p_eyel   = i;
        else if (l2d_param_is(id, "ParamEyeROpen"))   s_p_eyer   = i;
        else if (l2d_param_is(id, "ParamBodyAngleX")) s_p_bodyx  = i;
        else if (l2d_param_is(id, "ParamBodyAngleY")) s_p_bodyy  = i;
        else if (l2d_param_is(id, "ParamBodyAngleZ")) s_p_bodyz  = i;
        else if (l2d_param_is(id, "ParamEyeBallX"))   s_p_eyeballx = i;
        else if (l2d_param_is(id, "ParamEyeBallY"))   s_p_eyebally = i;
        else if (l2d_param_is(id, "ParamArmLA"))      s_p_arml = i;
        else if (l2d_param_is(id, "ParamArmRA"))      s_p_armr = i;

        /* Register the parameters the procedural idle randomises. Arm,
         * shoulder, bust and body-angle parameters are deliberately excluded:
         * the arms are owned by the CubismPose machine (writing ParamArmLA and
         * ParamArmLB at once is exactly what drew several arm poses on top of
         * each other), and the baked idle motion already animates the body. */
        if (s_pose_n < POSE_MAX &&
            (l2d_param_prefix(id, "ParamEyeBall") ||
             l2d_param_prefix(id, "ParamMouthOpen") ||
             l2d_param_prefix(id, "ParamHairAhoge"))) {
            s_pose_param[s_pose_n++] = i;
        }

    }

    /* log the touch-tracked parameter ranges so per-model tuning is easy */
    ESP_LOGI(TAG, "touch ranges: headX[%.2f..%.2f] headY[%.2f..%.2f] headZ[%.2f..%.2f] bodyX[%.2f..%.2f] bodyY[%.2f..%.2f] bodyZ[%.2f..%.2f] eyeX[%.2f..%.2f] eyeY[%.2f..%.2f]",
             s_p_anglex >= 0 ? (double)s_pmin[s_p_anglex] : 0.0, s_p_anglex >= 0 ? (double)s_pmax[s_p_anglex] : 0.0,
             s_p_angley >= 0 ? (double)s_pmin[s_p_angley] : 0.0, s_p_angley >= 0 ? (double)s_pmax[s_p_angley] : 0.0,
             s_p_anglez >= 0 ? (double)s_pmin[s_p_anglez] : 0.0, s_p_anglez >= 0 ? (double)s_pmax[s_p_anglez] : 0.0,
             s_p_bodyx >= 0 ? (double)s_pmin[s_p_bodyx] : 0.0, s_p_bodyx >= 0 ? (double)s_pmax[s_p_bodyx] : 0.0,
             s_p_bodyy >= 0 ? (double)s_pmin[s_p_bodyy] : 0.0, s_p_bodyy >= 0 ? (double)s_pmax[s_p_bodyy] : 0.0,
             s_p_bodyz >= 0 ? (double)s_pmin[s_p_bodyz] : 0.0, s_p_bodyz >= 0 ? (double)s_pmax[s_p_bodyz] : 0.0,
             s_p_eyeballx >= 0 ? (double)s_pmin[s_p_eyeballx] : 0.0, s_p_eyeballx >= 0 ? (double)s_pmax[s_p_eyeballx] : 0.0,
             s_p_eyebally >= 0 ? (double)s_pmin[s_p_eyebally] : 0.0, s_p_eyebally >= 0 ? (double)s_pmax[s_p_eyebally] : 0.0);

    /* initialize the pose targets to the model defaults */
    for (int i = 0; i < s_pose_n; i++) {
        s_pose_target[i] = s_pdef[s_pose_param[i]];
        s_pose_cur[i]    = s_pdef[s_pose_param[i]];
    }
    s_pose_timer = l2d_rand(2.0f, 4.0f);

    s_D = (int)rd_u32(&r);
    if (s_D < 1 || s_D > 2048) {
        ESP_LOGE(TAG, "bad drawable count %d", s_D);
        return -4;
    }
    s_draw = (hiyori_drawable_t *)malloc(sizeof(hiyori_drawable_t) * s_D);
    if (!s_draw) return -2;
    memset(s_draw, 0, sizeof(hiyori_drawable_t) * s_D);

    /* Per-frame drawable opacity. The baked opacity stays in s_draw[].opacity
     * (the rest pose); motion drawable-opacity curves and the pose machine both
     * write this scratch copy, which is reset from s_draw[] every frame. */
    s_draw_op = (float *)malloc(sizeof(float) * s_D);
    if (!s_draw_op) return -2;

    /* v3: parameter-driven opacity curves (see s_draw_op_param). */
    int has_op_bind = (l2d_version >= 3);
    s_draw_op_param = (int *)malloc(sizeof(int) * s_D);
    s_draw_op_cp = (float *)malloc(sizeof(float) * 5 * s_D);
    s_draw_op255 = (int *)malloc(sizeof(int) * s_D);
    if (!s_draw_op_param || !s_draw_op_cp || !s_draw_op255) return -2;
    for (int d = 0; d < s_D; d++) {
        s_draw_op_param[d] = -1;
        s_draw_op255[d] = 255;
        for (int i = 0; i < 5; i++) s_draw_op_cp[d * 5 + i] = 1.0f;
    }

    s_totalVerts = 0;
    int totalInds = 0;
    for (int d = 0; d < s_D; d++) {
        if (!l2d_may_read(&r, 2)) {
            ESP_LOGE(TAG, ".l2d truncated at drawable %d/%d", d, s_D);
            return -4;
        }
        uint16_t n_len = rd_u16(&r);
        if (!l2d_may_read(&r, (size_t)n_len + 4 + 4 + 4 + 4 + 4 + 4)) {
            ESP_LOGE(TAG, ".l2d truncated at drawable %d/%d", d, s_D);
            return -4;
        }
        char dname[48];
        uint16_t n = (n_len >= sizeof(dname)) ? sizeof(dname) - 1 : n_len;
        memcpy(dname, r.p, n);
        dname[n] = 0;
        r.p += n_len; /* drawable id (full declared length, not the clamped one) */
        int tex = rd_i32(&r);
        int order = rd_i32(&r);
        int blend = rd_i32(&r);
        float opacity = rd_f32(&r);
        int vc = (int)rd_u32(&r);
        int ic = (int)rd_u32(&r);
        /* vc*16 + ic*2 + 4 + mc*4 + 1 (+ op binding) must all be present. The
         * geometry is the only block whose size is data-driven, so bound it
         * against the file else a garbage vc runs r.p far past l2d_end and the
         * following reads (and the pass-2 writes) go out of bounds. */
        if (vc < 0 || ic < 0 ||
            !l2d_may_read(&r, (size_t)vc * 16 + (size_t)ic * 2 + 4 + 1)) {
            ESP_LOGE(TAG, "drawable %d geometry out of range (v=%d i=%d)", d, vc, ic);
            return -4;
        }
        if (s_totalVerts + vc > 65535 || totalInds + ic > 0x7FFFFFFF) {
            ESP_LOGE(TAG, "drawable %d overflows the vertex/index budget", d);
            return -4;
        }

        /* (the old "ARM_L_B" name heuristic used to zero these here; the pose
         * machine now elects the right arm variant from real motion data.) */

        s_draw[d].order = order;
        s_draw[d].blend = blend;
        s_draw[d].opacity = opacity;
        s_draw[d].vcount = vc;
        s_draw[d].icount = ic;
        s_draw[d].vbase = s_totalVerts;
        s_draw[d].ibase = totalInds;
        s_draw[d].tex = tex;

        for (int v = 0; v < vc; v++) {
            (void)rd_f32(&r); (void)rd_f32(&r);  /* x, y (base) */
            (void)rd_f32(&r); (void)rd_f32(&r);  /* u, v */
        }
        r.p += ic * 2; /* indices */

        int mc = (int)rd_u32(&r);
        if (mc < 0 || !l2d_may_read(&r, (size_t)mc * 4 + 1 + (has_op_bind ? 24 : 0))) {
            ESP_LOGE(TAG, "drawable %d mask list out of range (%d)", d, mc);
            return -4;
        }
        /* Duplicate mask entries are legal in moc3 (mao d=51 lists 9 twice) and
         * are idempotent in Core, but they waste a mask slot in the fixed-size
         * per-drawable table and can push a real mask out. Drop repeats. */
        int stored = 0;
        for (int m = 0; m < mc; m++) {
            int mv = (int)rd_u32(&r);
            int dup = 0;
            for (int k = 0; k < stored; k++) {
                if (s_draw[d].mask[k] == mv) { dup = 1; break; }
            }
            if (dup) continue;
            if (stored < MAX_MASK_PER_DRAW) s_draw[d].mask[stored++] = mv;
        }
        s_draw[d].mask_count = stored;
        for (int m = stored; m < MAX_MASK_PER_DRAW; m++) s_draw[d].mask[m] = -1;
        s_draw[d].flags = r.p[0]; r.p += 1;
        if (has_op_bind) {
            s_draw_op_param[d] = (int)rd_i32(&r);
            for (int i = 0; i < 5; i++) s_draw_op_cp[d * 5 + i] = rd_f32(&r);
            if (s_draw_op_param[d] < 0 || s_draw_op_param[d] >= s_P) {
                s_draw_op_param[d] = -1;
            }
        }

        s_totalVerts += vc;
        totalInds += ic;
    }

    /* Part -> drawable table (v2). The pose machine needs it to fold a part's
     * elected opacity onto the drawables that part owns. v4 also carries each
     * part's parent part index, so the fold can cascade down the part tree the
     * way Cubism Core does. */
    if (l2d_version >= 2) {
        size_t consumed = 0;
        int prc = part_table_load(r.p, p + l2d_len, l2d_version >= 4, &consumed);
        if (prc != 0) {
            ESP_LOGE(TAG, "part table missing/corrupt (%d)", prc);
            return -4;
        }
        if (!l2d_may_read(&r, consumed)) {
            ESP_LOGE(TAG, ".l2d truncated inside the part table (%u bytes)",
                     (unsigned)consumed);
            return -4;
        }
        r.p += consumed; /* step over the part table to reach totalVerts */
        s_part_table_bytes = consumed;
    } else {
        ESP_LOGW(TAG, "legacy .l2d (no part table); pose switching off");
    }
    if (!l2d_may_read(&r, 4)) {
        ESP_LOGE(TAG, ".l2d truncated before totalVerts");
        return -4;
    }
    (void)rd_u32(&r); /* totalVerts */
    /* Where the sparse weights begin (both the sizing walk and the fill walk
     * jump back here). NOTE: this must be captured *after* the totalVerts
     * word — the writer emits it between the part table and the weight blob,
     * so capturing it before made every rewind read totalVerts as the first
     * parameter's keyform count and desync the whole table. */
    const uint8_t *p_weights = r.p;

    /* rewind: we must re-read positions/uvs/indices now that sizes are known */
    /* (the first pass discarded them) */

    /* allocate */
    size_t vn = (size_t)s_totalVerts;
    s_base = (float *)l2d_alloc(vn * 2 * sizeof(float));
    s_uv   = (float *)l2d_alloc(vn * 2 * sizeof(float));
    s_pos  = (float *)l2d_alloc(vn * 2 * sizeof(float));
    s_sx   = (float *)l2d_alloc(vn * sizeof(float));
    s_sy   = (float *)l2d_alloc(vn * sizeof(float));
    s_idx  = (uint16_t *)l2d_alloc((size_t)totalInds * sizeof(uint16_t));
    if (!s_base || !s_uv || !s_pos || !s_sx || !s_sy || !s_idx) return -2;

    /* re-parse the whole blob from the start, this time keeping the data */
    r.p = p;
    (void)rd_u32(&r); /* magic */
    (void)rd_u32(&r); /* version */
    int np = (int)rd_u32(&r);
    for (int i = 0; i < np; i++) {
        uint16_t n = rd_u16(&r); r.p += n;
        (void)rd_f32(&r); (void)rd_f32(&r); (void)rd_f32(&r);
        if (l2d_version >= 3) (void)rd_f32(&r);
    }
    int nd = (int)rd_u32(&r);
    if (nd != s_D) {
        ESP_LOGE(TAG, "pass 2 drawable count mismatch (%d != %d)", nd, s_D);
        return -4;
    }
    s_xmin = 1e9f; s_xmax = -1e9f; s_ymin = 1e9f; s_ymax = -1e9f;
    for (int d = 0; d < nd; d++) {
        if (!l2d_may_read(&r, 2)) return -4;
        uint16_t n = rd_u16(&r); r.p += n;
        (void)rd_i32(&r); (void)rd_i32(&r); (void)rd_i32(&r); (void)rd_f32(&r);
        int vc = (int)rd_u32(&r);
        int ic = (int)rd_u32(&r);
        if (vc != s_draw[d].vcount || ic != s_draw[d].icount) {
            ESP_LOGE(TAG, "drawable %d changed between passes (v %d->%d, i %d->%d)",
                     d, s_draw[d].vcount, vc, s_draw[d].icount, ic);
            return -4;
        }
        if (!l2d_may_read(&r, (size_t)vc * 16 + (size_t)ic * 2 + 4 + 1)) {
            ESP_LOGE(TAG, ".l2d truncated in pass 2 at drawable %d", d);
            return -4;
        }
        int vbase = s_draw[d].vbase;
        int ibase = s_draw[d].ibase;
        for (int v = 0; v < vc; v++) {
            float x = rd_f32(&r), y = rd_f32(&r);
            float u = rd_f32(&r), vv = rd_f32(&r);
            int k = (vbase + v) * 2;
            s_base[k + 0] = x; s_base[k + 1] = y;
            s_uv[k + 0] = u;   s_uv[k + 1] = vv;
            if (x < s_xmin) s_xmin = x; if (x > s_xmax) s_xmax = x;
            if (y < s_ymin) s_ymin = y; if (y > s_ymax) s_ymax = y;
        }
        for (int i = 0; i < ic; i++) s_idx[ibase + i] = rd_u16(&r);
        int mc = (int)rd_u32(&r);
        for (int m = 0; m < mc; m++) (void)rd_u32(&r);
        r.p += 1; /* flags */
        /* v3 drawable -> parameter opacity binding. Pass 1 consumes these six
         * words; this pass used to skip them, so from the first bound drawable
         * on the two passes disagreed and everything read afterwards was
         * misaligned garbage (the weight table and the canvas trailer). */
        if (has_op_bind) { (void)rd_i32(&r); for (int i = 0; i < 5; i++) (void)rd_f32(&r); }
    }

    /* Step over the part table and the global totalVerts word so the weight
     * walk below starts exactly where pass 1 left off. The writer emits both
     * between the drawables and the weight blob, and pass 2 only re-reads the
     * geometry — without this skip the walk reads the part table's first word
     * as the first parameter's keyform count and the whole table desyncs. */
    if (!l2d_may_read(&r, s_part_table_bytes + 4)) {
        ESP_LOGE(TAG, ".l2d truncated before the weight blob (part table %u bytes)",
                 (unsigned)s_part_table_bytes);
        return -4;
    }
    r.p += s_part_table_bytes + 4; /* part table + totalVerts */

    /* sparse weights */
    s_w_off = (int *)malloc(sizeof(int) * (s_P + 1));
    if (!s_w_off) return -2;
    int total_w = 0;
    /* v5 per-parameter keyform header (K values + K floats), then entries */
    int total_k = 0, total_dq = 0;
    if (s_v5) {
        s_w_nk    = (int *)malloc(sizeof(int) * (s_P + 1));
        s_w_koff  = (int *)malloc(sizeof(int) * (s_P + 1));
        s_w_dqoff = (int *)malloc(sizeof(int) * (s_P + 1));
        if (!s_w_nk || !s_w_koff || !s_w_dqoff) return -2;
    }
    for (int i = 0; i < s_P; i++) {
        s_w_off[i] = total_w;
        int nk = 1;
        if (s_v5) {
            if (!l2d_may_read(&r, 4)) { ESP_LOGE(TAG, "weight table truncated (param %d of %d)", i, s_P); return -4; }
            nk = (int)rd_u32(&r);
            if (nk < 1 || nk > 4096) { ESP_LOGE(TAG, "bad keyform count %d (param %d)", nk, i); return -4; }
            s_w_nk[i]    = nk;
            s_w_koff[i]  = total_k;
            s_w_dqoff[i] = total_dq;
            total_k += nk;
            if (!l2d_may_read(&r, (size_t)nk * 4)) { ESP_LOGE(TAG, "weight keyforms truncated (param %d)", i); return -4; }
            r.p += (size_t)nk * 4; /* the K keyform values sit before `count` */
        }
        if (!l2d_may_read(&r, 4)) { ESP_LOGE(TAG, "weight table truncated (param %d of %d)", i, s_P); return -4; }
        int cnt = (int)rd_u32(&r);
        if (cnt < 0 || cnt > 65536) { ESP_LOGE(TAG, "bad weight count %d (param %d)", cnt, i); return -4; }
        total_w += cnt;
        if (s_v5) {
            size_t need = (size_t)cnt * (4 + (size_t)nk * 4);
            total_dq += cnt * nk;
            /* skip per-entry {u32 vertexIdx, i16 dx[nk], i16 dy[nk]} */
            if (!l2d_may_read(&r, need)) { ESP_LOGE(TAG, "weight entries truncated (param %d of %d)", i, s_P); return -4; }
            r.p += need;
        } else {
            if (!l2d_may_read(&r, (size_t)cnt * 12)) { ESP_LOGE(TAG, "weight entries truncated (param %d of %d)", i, s_P); return -4; }
            for (int e = 0; e < cnt; e++) { (void)rd_u32(&r); (void)rd_f32(&r); (void)rd_f32(&r); }
        }
    }
    s_w_off[s_P] = total_w;
    s_w_entries = total_w;

    if (s_v5) {
        s_w_koff[s_P]  = total_k;
        s_w_dqoff[s_P] = total_dq;
        s_w_key  = (float *)l2d_alloc((size_t)total_k * sizeof(float));
        s_w_dq   = (int16_t *)l2d_alloc((size_t)total_dq * 2 * sizeof(int16_t));
        s_w_vert = (uint32_t *)l2d_alloc((size_t)total_w * sizeof(uint32_t));
        if (!s_w_key || !s_w_dq || !s_w_vert) return -2;
    } else {
        s_w_vert = (uint32_t *)l2d_alloc((size_t)total_w * sizeof(uint32_t));
        s_w_dx   = (float *)l2d_alloc((size_t)total_w * sizeof(float));
        s_w_dy   = (float *)l2d_alloc((size_t)total_w * sizeof(float));
        if (!s_w_vert || !s_w_dx || !s_w_dy) return -2;
    }

    /* rewind to the weights section and read them again */
    r.p = p_weights;
    for (int i = 0; i < s_P; i++) {
        int nk = 1;
        if (s_v5) {
            nk = (int)rd_u32(&r);
            for (int k = 0; k < nk; k++) s_w_key[s_w_koff[i] + k] = rd_f32(&r);
        }
        int cnt = (int)rd_u32(&r);
        for (int e = 0; e < cnt; e++) {
            s_w_vert[s_w_off[i] + e] = rd_u32(&r);
            if (s_v5) {
                /* keep the baker's on-disk layout (all K dx, then all K dy) so
                 * the read is a straight copy; the deform loop walks it with a
                 * stride of nk. */
                int16_t *dst = s_w_dq + ((size_t)s_w_dqoff[i] + (size_t)e * (size_t)nk) * 2;
                for (int k = 0; k < nk; k++) dst[k]      = rd_i16(&r);
                for (int k = 0; k < nk; k++) dst[nk + k] = rd_i16(&r);
            } else {
                s_w_dx[s_w_off[i] + e] = rd_f32(&r);
                s_w_dy[s_w_off[i] + e] = rd_f32(&r);
            }
        }
    }
    if (!l2d_may_read(&r, 12)) {
        ESP_LOGE(TAG, ".l2d truncated before the canvas trailer (weights desynced: P=%d total_w=%d)",
                 s_P, total_w);
        return -4;
    }

    /* v2+ trailer: the Core's nominal canvas + pixels-per-unit, needed for the
     * pose-independent fit in hiyori_update_transform(). */
    s_canvas_w = s_canvas_h = s_ppu = 0.0f;
    if (l2d_version >= 2) {
        s_canvas_w = rd_f32(&r);
        s_canvas_h = rd_f32(&r);
        s_ppu      = rd_f32(&r);
        if (s_ppu <= 0.0f) s_ppu = (s_canvas_w > 0.0f) ? s_canvas_w : 1.0f;
    }

    /* Part switching is driven entirely by the pose machine (see pose_update);
     * no arm variant is hidden at load time. */
    /* screen transform: draw the character upright (head at top) into the
     * 480x800 portrait buffer, matching LVGL's vertical orientation. */
    hiyori_update_transform();

    /* load the texture atlas pages into PSRAM, packed as RGB565 + 8-bit alpha in
     * one 32-bit word so the rasteriser needs a single load per texel. Most
     * models use one page; some split the artwork across two or three pages
     * (e.g. Haru). */
    {
        const uint8_t *trgb[MAX_TEX]   = { tex0_rgb, tex1_rgb, tex2_rgb };
        const uint8_t *talpha[MAX_TEX] = { tex0_alpha, tex1_alpha, tex2_alpha };
        int has[MAX_TEX] = { 1, has_tex1, has_tex2 };
        const size_t n_tex = (size_t)s_tex_sz * s_tex_sz;
        s_tex_count = 0;
        for (int t = 0; t < MAX_TEX; t++) {
            if (!has[t] || trgb[t] == NULL || talpha[t] == NULL) break;
            s_tex[t] = (uint32_t *)l2d_alloc(n_tex * 4);
            if (!s_tex[t]) return -2;
            /* On-disk pages are RGB565 (little-endian bytes) and 8-bit alpha.
             * Packed byte-wise so the source blob needs no particular
             * alignment. */
            const uint8_t *src  = trgb[t];
            const uint8_t *srca = talpha[t];
            uint32_t *dst = s_tex[t];
            for (size_t i = 0; i < n_tex; i++) {
                uint32_t c = (uint32_t)src[2 * i] |
                             ((uint32_t)src[2 * i + 1] << 8);
                dst[i] = c | ((uint32_t)srca[i] << 24);
            }
            s_tex_count = t + 1;
        }
    }
    /* clamp texture indices in case the model references a page we lack */
    {
        int clamped = 0, max_tex = 0;
        for (int d = 0; d < s_D; d++) {
            if (s_draw[d].tex > max_tex) max_tex = s_draw[d].tex;
            if (s_draw[d].tex < 0 || s_draw[d].tex >= s_tex_count) {
                s_draw[d].tex = 0;
                clamped++;
            }
        }
        if (clamped > 0) {
            ESP_LOGW(TAG, "model uses %d texture page(s) but only %d loaded; "
                     "%d drawable(s) clamped to page 0 (wrong texture!)",
                     max_tex + 1, s_tex_count, clamped);
        }
    }

    /* sort drawables by render order (ascending = back to front) */
    s_order = (int *)malloc(sizeof(int) * s_D);
    if (!s_order) return -2;
    for (int d = 0; d < s_D; d++) s_order[d] = d;
    /* insertion sort is fine for 83 items */
    for (int i = 1; i < s_D; i++) {
        int key = s_order[i];
        int j = i - 1;
        while (j >= 0 && s_draw[s_order[j]].order > s_draw[key].order) {
            s_order[j + 1] = s_order[j];
            j--;
        }
        s_order[j + 1] = key;
    }

    /* identify mask drawables and allocate one coverage buffer each */
    s_K = 0;
    for (int d = 0; d < s_D; d++) {
        s_draw[d].mask_k = -1;
        for (int m = 0; m < s_draw[d].mask_count; m++) {
            int md = s_draw[d].mask[m];
            if (md < 0 || md >= s_D) continue;
            s_draw[md].is_mask = 1;
            int k = mask_slot(md);
            if (k < 0 && s_K < MAX_MASKS) {
                uint8_t *buf = (uint8_t *)l2d_alloc((size_t)s_mw * s_mh);
                if (buf != NULL) {
                    s_mask_drawable[s_K] = md;
                    s_mask_buf[s_K] = buf;
                    s_K++;
                }
                /* allocation failure: this mask has no coverage buffer, so
                 * drawables it clips just render unclipped (safe degradation) */
            }
        }
    }
    ESP_LOGI(TAG, "clip masks: %d", s_K);

    /* Build the reverse map mask -> drawables it clips, plus a per-drawable
     * slot cache. The per-frame mask clear needs to know which drawables
     * contribute to a mask's clear region; doing that with a nested scan over
     * all drawables costs O(K*D) in BOTH worker tasks every frame. */
    free(s_mask_users);
    s_mask_users = NULL;
    for (int k = 0; k <= s_K; k++) s_mask_ubase[k] = 0;
    if (s_K > 0) {
        int *cnt = (int *)calloc((size_t)s_K, sizeof(int));
        if (cnt != NULL) {
            for (int d = 0; d < s_D; d++) {
                int k = (s_draw[d].mask_count > 0) ? mask_slot(s_draw[d].mask[0]) : -1;
                s_draw[d].mask_k = k;
                if (k >= 0) cnt[k]++;
            }
            int total = 0;
            for (int k = 0; k < s_K; k++) { s_mask_ubase[k] = total; total += cnt[k]; }
            s_mask_ubase[s_K] = total;
            if (total > 0) s_mask_users = (int *)malloc((size_t)total * sizeof(int));
            if (s_mask_users != NULL) {
                int *fill = (int *)calloc((size_t)s_K, sizeof(int));
                if (fill != NULL) {
                    for (int d = 0; d < s_D; d++) {
                        int k = s_draw[d].mask_k;
                        if (k >= 0) s_mask_users[s_mask_ubase[k] + fill[k]++] = d;
                    }
                    free(fill);
                } else {
                    free(s_mask_users);
                    s_mask_users = NULL;
                }
            }
            free(cnt);
        }
        if (s_mask_users == NULL) {
            /* fall back to the linear mask_slot() scan in the draw loop */
            for (int k = 0; k <= s_K; k++) s_mask_ubase[k] = 0;
            for (int d = 0; d < s_D; d++) s_draw[d].mask_k = -1;
        }
    }

    /* diagnostic: list every drawable that will actually be drawn, so missing
     * parts can be matched against the host-side preview */
    {
        int drawn = 0;
        for (int d = 0; d < s_D; d++) {
            if (s_draw[d].opacity <= 0.001f) continue;
            drawn++;
            ESP_LOGI(TAG, "draw[%2d] v=%3d i=%4d tex=%d order=%d",
                     d, s_draw[d].vcount, s_draw[d].icount,
                     s_draw[d].tex, s_draw[d].order);
        }
        ESP_LOGI(TAG, "drawn drawables: %d / %d", drawn, s_D);
    }

    return 0;
}

/* Load the model baked into flash (the default at boot). Compiled out when the
 * generated hiyori_data/ directory is absent, in which case no model is
 * embedded and every model comes from the SD card. */
static int hiyori_load(void)
{
#if L2D_HAVE_EMBEDDED_MODEL
    return hiyori_load_from(hiyori_l2d, hiyori_l2d_len,
                            hiyori_tex_rgb, hiyori_tex_alpha, hiyori_tex_rgb_len,
                            hiyori_tex1_rgb, hiyori_tex1_alpha,
                            hiyori_tex2_rgb, hiyori_tex2_alpha,
                            hiyori_tex1_rgb_len == hiyori_tex_rgb_len &&
                            hiyori_tex1_alpha_len == hiyori_tex_alpha_len,
                            hiyori_tex2_rgb_len == hiyori_tex_rgb_len &&
                            hiyori_tex2_alpha_len == hiyori_tex_alpha_len);
#else
    return -1;
#endif
}

/* ---------------- rasterizer ---------------- */

/* Largest k >= 0 with k*n <= a, using a C99-correct division (a can be
 * negative; C truncates toward zero, which would round the wrong way). */
static inline int32_t l2d_floor_div(int32_t a, int32_t n)
{
    int32_t q = a / n;
    if (a - q * n < 0) q--;
    return q;
}

/* Largest x interval [xs, *xb] over which both 8.8 fixed-point UV coordinates
 * stay inside [0, tex_sz-1]. The scanline UV walk is linear, so the two range
 * tests can be solved once per scanline instead of once per pixel: the
 * innermost loop then indexes the atlas with no clamping at all. Only the safe
 * *leading* part of the scanline is reported; the caller runs the clamped loop
 * over [*xb+1, xe]. Returns 0 when there is no worthwhile safe run.
 *
 * Both ranges are expressed in the un-flipped accumulator space, which is valid
 * because tv = (tex_sz-1) - (TV>>8) is a bijection from [0, hi] onto
 * [0, tex_sz-1]. The clamping in the slow loop is deliberately over-eager (it
 * folds [-256, -1] onto texel 0), so the fast span uses the *strict* lower
 * bound and hands the boundary pixel back to the clamped loop. */
static int hiyori_uv_span(int32_t TU, int32_t dTU, int32_t TV, int32_t dTV,
                          int tex_sz, int xs, int xe, int *xb)
{
    const int32_t hi = (int32_t)(tex_sz - 1) << 8;
    /* first accumulator value whose >>8 is still texel 0 (not the clamp) */
    const int32_t lo = 256;
    int b = xe;

    if (dTU > 0) {
        if (TU < lo) return 0;
        int32_t lim = hi - TU;
        if (lim < 0) return 0;
        int32_t k = xs + l2d_floor_div(lim, dTU);
        if (k < b) b = (int)k;
    } else if (dTU < 0) {
        if (TU < lo || TU > hi) return 0;
        int32_t k = xs + l2d_floor_div(TU - lo, -dTU);
        if (k < b) b = (int)k;
    } else if (TU < lo || TU > hi) {
        return 0;
    }
    if (dTV > 0) {
        if (TV < 0) return 0;
        int32_t lim = hi - TV;
        if (lim < 0) return 0;
        int32_t k = xs + l2d_floor_div(lim, dTV);
        if (k < b) b = (int)k;
    } else if (dTV < 0) {
        if (TV < 0 || TV > hi) return 0;
        int32_t k = xs + l2d_floor_div(TV, -dTV);
        if (k < b) b = (int)k;
    } else if (TV < 0 || TV > hi) {
        return 0;
    }
    if (b < xs + 8) return 0;   /* too few safe pixels to pay for the split */
    *xb = b;
    return 1;
}

static void hiyori_draw_tri(float x0, float y0, float u0, float v0,
                            float x1, float y1, float u1, float v1,
                            float x2, float y2, float u2, float v2,
                            int alpha_mul, int blend, int tex,
                            const uint8_t *mask, int inverted,
                            int band_y0, int band_y1)
{
    /* sort the three vertices by ascending y: a=top, b=middle, c=bottom */
    float ax = x0, ay = y0, au = u0, av = v0;
    float bx = x1, by = y1, bu = u1, bv = v1;
    float cx = x2, cy = y2, cu = u2, cv = v2;
#define SWAPF(p, q) do { float t; t = p; p = q; q = t; } while (0)
    if (ay > by) { SWAPF(ax, bx); SWAPF(ay, by); SWAPF(au, bu); SWAPF(av, bv); }
    if (ay > cy) { SWAPF(ax, cx); SWAPF(ay, cy); SWAPF(au, cu); SWAPF(av, cv); }
    if (by > cy) { SWAPF(bx, cx); SWAPF(by, cy); SWAPF(bu, cu); SWAPF(bv, cv); }
#undef SWAPF

    if (cy - ay < 1e-6f) return;   /* degenerate */

    /* scanline range: pixel centers y+0.5 must lie within [ay, cy] */
    int ymin = l2d_ceil_i(ay - 0.5f);
    int ymax = l2d_floor_i(cy - 0.5f);
    if (ymin < 0) ymin = 0;
    if (ymax > s_rh - 1) ymax = s_rh - 1;
    if (ymin < band_y0) ymin = band_y0;   /* clip to this worker's band */
    if (ymax > band_y1) ymax = band_y1;
    if (ymin > ymax) return;

    const int tex_sz = s_tex_sz;
    const float Tf = (float)(tex_sz - 1);
    au *= Tf; av *= Tf; bu *= Tf; bv *= Tf; cu *= Tf; cv *= Tf;

    const int alpha_is_one = (alpha_mul == 255);
    /* Cubism blend modes: 1 = additive. 3/4 (screen family) are not emitted by
     * any shipped model, so keep their historical additive treatment; 2 =
     * multiply. */
    const int bmode = (blend == 2) ? 2 : ((blend == 1 || blend == 3 || blend == 4) ? 1 : 0);
    const uint32_t *tpage = s_tex[tex];

    float invAC = 1.0f / (cy - ay);
    /* The short edge is split at the middle vertex, so a scanline needs either
     * 1/(by-ay) or 1/(cy-by). Both are constant for the whole triangle: hoist
     * the divisions (and the degenerate-edge test that used to run per row)
     * out of the scanline loop. */
    const int has_ab = (by > ay);
    const float invAB = has_ab ? (1.0f / (by - ay)) : 0.0f;
    const int has_bc = ((cy - by) >= 1e-6f);
    const float invBC = has_bc ? (1.0f / (cy - by)) : 0.0f;

    /* Specialised inner loops. alpha_is_one, mask presence and the blend mode
     * are all constant for a whole triangle, but were tested once per
     * pixel. Emitting one loop per combination removes three branches from the
     * hottest loop in the engine. */
#define L2D_DRAW_PIXELS(ALPHA_ONE, USE_MASK, BLEND_MODE)                       \
    do {                                                                       \
        for (int x = xs; x <= xe; x++) {                                       \
            int tu = TU >> 8;                                                  \
            if (tu < 0) tu = 0; else if (tu >= tex_sz) tu = tex_sz - 1;        \
            int tv = (tex_sz - 1) - (TV >> 8);                                 \
            if (tv < 0) tv = 0; else if (tv >= tex_sz) tv = tex_sz - 1;        \
            if (tv != tv_last) { tv_last = tv; trow = tpage + tv * tex_sz; }   \
            uint32_t tval = trow[tu];                                          \
            int a = L2D_TEX_A(tval);                                           \
            if (ALPHA_ONE) {                                                   \
                if (a <= 0) { TU += dTU; TV += dTV; continue; }                \
            } else {                                                           \
                a = (a * alpha_mul) >> 8;                                      \
                if (a <= 0) { TU += dTU; TV += dTV; continue; }                \
            }                                                                  \
            if (USE_MASK) {                                                    \
                int m = mrow[x >> 1];                                          \
                if (inverted) m = 255 - m;                                     \
                a = (a * m) >> 8;                                              \
                if (a <= 0) { TU += dTU; TV += dTV; continue; }                \
            }                                                                  \
            uint16_t c = L2D_TEX_RGB(tval);                                    \
            if (BLEND_MODE == 1) {                                             \
                dst[x] = l2d_add(dst[x], c, a);                                \
            } else if (BLEND_MODE == 2) {                                      \
                dst[x] = l2d_mul(dst[x], c, a);                                \
            } else if (a >= 255) {                                             \
                dst[x] = c;                                                    \
            } else {                                                           \
                dst[x] = l2d_blend(dst[x], c, a);                              \
            }                                                                  \
            TU += dTU; TV += dTV;                                              \
        }                                                                      \
    } while (0)

    /* Fast path for the UV-safe span: both fixed-point coordinates are known
     * to be in range, so the two clamps disappear. The V row pointer is still
     * rebuilt whenever the sampled row changes (dVdx == 0 is only a special
     * case of that test, so sloped triangles keep sampling correctly). */
#define L2D_DRAW_PIXELS_FAST(ALPHA_ONE, USE_MASK, BLEND_MODE)                  \
    do {                                                                       \
        for (int x = xs; x <= fb; x++) {                                       \
            int tu = TU >> 8;                                                  \
            int tv = (tex_sz - 1) - (TV >> 8);                                 \
            if (tv != tv_last) { tv_last = tv; trow = tpage + tv * tex_sz; }   \
            uint32_t tval = trow[tu];                                          \
            int a = L2D_TEX_A(tval);                                           \
            if (ALPHA_ONE) {                                                   \
                if (a <= 0) { TU += dTU; TV += dTV; continue; }                \
            } else {                                                           \
                a = (a * alpha_mul) >> 8;                                      \
                if (a <= 0) { TU += dTU; TV += dTV; continue; }                \
            }                                                                  \
            if (USE_MASK) {                                                    \
                int m = mrow[x >> 1];                                          \
                if (inverted) m = 255 - m;                                     \
                a = (a * m) >> 8;                                              \
                if (a <= 0) { TU += dTU; TV += dTV; continue; }                \
            }                                                                  \
            uint16_t c = L2D_TEX_RGB(tval);                                    \
            if (BLEND_MODE == 1) {                                             \
                dst[x] = l2d_add(dst[x], c, a);                                \
            } else if (BLEND_MODE == 2) {                                      \
                dst[x] = l2d_mul(dst[x], c, a);                                \
            } else if (a >= 255) {                                             \
                dst[x] = c;                                                    \
            } else {                                                           \
                dst[x] = l2d_blend(dst[x], c, a);                              \
            }                                                                  \
            TU += dTU; TV += dTV;                                              \
        }                                                                      \
    } while (0)

    /* Every edge coordinate is linear in y, so "start + t * slope" costs one
     * multiply per coordinate per scanline. Evaluate the first row once and
     * then advance each coordinate with a single add per row instead: the two
     * long-edge and six short-edge coordinates drop from 8 multiplies to 8
     * adds per scanline. Both short-edge accumulators (a->b and b->c) are
     * stepped every row so the choice between them stays a plain select. */
    const float dxL = (cx - ax) * invAC;
    const float duL = (cu - au) * invAC;
    const float dvL = (cv - av) * invAC;
    const float dxAB = has_ab ? (bx - ax) * invAB : 0.0f;
    const float duAB = has_ab ? (bu - au) * invAB : 0.0f;
    const float dvAB = has_ab ? (bv - av) * invAB : 0.0f;
    const float dxBC = has_bc ? (cx - bx) * invBC : 0.0f;
    const float duBC = has_bc ? (cu - bu) * invBC : 0.0f;
    const float dvBC = has_bc ? (cv - bv) * invBC : 0.0f;

    const float ty0 = (float)ymin + 0.5f;
    const float fl0 = (ty0 - ay) * invAC;
    float xL = ax + fl0 * (cx - ax);
    float uL = au + fl0 * (cu - au);
    float vL = av + fl0 * (cv - av);

    /* a degenerate edge has invAB/invBC == 0, so its accumulator is a constant
     * that is never selected; no NaN can arise because (ty0 - ay) is finite. */
    const float fsAB = (ty0 - ay) * invAB;
    const float fsBC = (ty0 - by) * invBC;
    float xS_ab = ax + fsAB * (bx - ax);
    float uS_ab = au + fsAB * (bu - au);
    float vS_ab = av + fsAB * (bv - av);
    float xS_bc = bx + fsBC * (cx - bx);
    float uS_bc = bu + fsBC * (cu - bu);
    float vS_bc = bv + fsBC * (cv - bv);

    /* A flat bottom (b->c degenerate) means rows below b have no short edge at
     * all: shrink the range once instead of testing and skipping every row. */
    if (!has_bc) {
        int lim = l2d_floor_i(by - 0.5f);
        if (lim < ymax) ymax = lim;
        if (ymin > ymax) return;
    }

    /* Last row whose pixel center still lies on the a->b edge. Comparing row
     * indices keeps a float compare and an add out of every scanline. */
    int y_ab_last = has_ab ? l2d_floor_i(by - 0.5f) : ymin - 1;

    for (int y = ymin; y <= ymax; y++) {
        float xS, uS, vS;
        if (y <= y_ab_last) { xS = xS_ab; uS = uS_ab; vS = vS_ab; }
        else                { xS = xS_bc; uS = uS_bc; vS = vS_bc; }

        float xl, xr, ul, vl, ur, vr;
        if (xL <= xS) { xl = xL; ul = uL; vl = vL; xr = xS; ur = uS; vr = vS; }
        else          { xl = xS; ul = uS; vl = vS; xr = xL; ur = uL; vr = vL; }

        /* ceil()/floor() via one float->int conversion plus a fixup: the values
         * are bounded by the screen so the conversion cannot overflow, and this
         * keeps the ceilf()/floorf() library calls off the scanline path. */
        const float fl_ = xl - 0.5f;
        const float fr_ = xr - 0.5f;
        int xs = (int)fl_; if ((float)xs < fl_) xs++;
        int xe = (int)fr_; if ((float)xe > fr_) xe--;
        if (xs < 0) xs = 0;
        if (xe > s_rw - 1) xe = s_rw - 1;
        if (xs > xe) goto next_row;
        /* Debug-only span counter, read solely by the ESP_LOGD prof block.
         * It used to be a relaxed atomic read-modify-write: one locked op per
         * scanline span, i.e. millions per frame, for a value nobody reads in
         * a release build. Now a plain add, and gone entirely when profiling
         * is off. */
        L2D_PROF_N(s_bbox_draw, xe - xs + 1);

        /* UV gradients along the span. The divide is skipped entirely when the
         * span is flat in both axes (common for axis-aligned pieces of the
         * mesh), and is also skipped for a degenerate zero-width span, where
         * 1/0 would otherwise poison the accumulators with inf/NaN. */
        const float du_span = ur - ul;
        const float dv_span = vr - vl;
        const float dx_span = xr - xl;
        float dUdx = 0.0f, dVdx = 0.0f;
        if (dx_span != 0.0f && (du_span != 0.0f || dv_span != 0.0f)) {
            const float invw = 1.0f / dx_span;
            dUdx = du_span * invw;
            dVdx = dv_span * invw;
        }

        /* 8.8 fixed point texel stepping (integer adds + shifts in the inner
         * loop replace float adds + float->int conversions). */
        const float F8 = 256.0f;
        int32_t TU = (int32_t)((ul + dUdx * ((float)xs + 0.5f - xl)) * F8);
        int32_t TV = (int32_t)((vl + dVdx * ((float)xs + 0.5f - xl)) * F8);
        int32_t dTU = (int32_t)(dUdx * F8);
        int32_t dTV = (int32_t)(dVdx * F8);

        int rowbase = y * s_rw;
        const uint8_t *mrow = mask ? &mask[(y >> 1) * s_mw] : NULL;
        uint16_t *dst = &s_fb[rowbase];
        /* Cubism UV v=0 is the BOTTOM row of the atlas in the way the texture
         * was baked to flash; flip V so the model samples the correct (upright)
         * texels. V still advances along the scanline, so the row pointer is
         * only rebuilt when the sampled row actually changes: the inner loop
         * keeps the "tv * tex_sz" multiply and both range tests off the common
         * (dVdx == 0) path without freezing V on sloped edges. */
        int tv_last = (tex_sz - 1) - (TV >> 8);
        if (tv_last < 0) tv_last = 0; else if (tv_last >= tex_sz) tv_last = tex_sz - 1;
        const uint32_t *trow = tpage + tv_last * tex_sz;
        /* Leading part of the span where neither UV coordinate needs clamping:
         * run it without the four per-pixel range tests, then fall through to
         * the clamped loops for the remainder. */
        int fb = -1;
        {
            /* Is the whole scanline free of UV clamping? TU/TV walk linearly
             * along the span, so the walk is monotone and testing the two
             * endpoints is exact: if both ends are inside the valid 8.8 range,
             * everything in between is too. This used to be solved with
             * hiyori_uv_span(), which ran up to two integer divisions plus four
             * range tests per scanline; with ~1600 small triangles per frame
             * that fixed cost was a measurable share of the rasteriser's time,
             * and it also refused to help spans shorter than 8 pixels. The
             * endpoint form has no division, no minimum length, and no branch
             * on the gradient being zero. int64 arithmetic keeps the
             * extrapolation exact for degenerate (near zero width) spans, where
             * the gradient itself can be huge. */
            const int32_t uv_hi = (int32_t)(tex_sz - 1) << 8;
            const int32_t w = xe - xs;
            const int64_t tu_end = (int64_t)TU + (int64_t)dTU * w;
            const int64_t tv_end = (int64_t)TV + (int64_t)dTV * w;
            if (TU >= 256 && TU <= uv_hi && tu_end >= 256 && tu_end <= uv_hi &&
                TV >= 0   && TV <= uv_hi && tv_end >= 0   && tv_end <= uv_hi) {
                fb = xe;
            }
        }
        if (fb >= 0) {
            if (alpha_is_one) {
                if (mrow) {
                    if (bmode == 1)      { L2D_DRAW_PIXELS_FAST(1, 1, 1); }
                    else if (bmode == 2) { L2D_DRAW_PIXELS_FAST(1, 1, 2); }
                    else                 { L2D_DRAW_PIXELS_FAST(1, 1, 0); }
                } else {
                    if (bmode == 1)      { L2D_DRAW_PIXELS_FAST(1, 0, 1); }
                    else if (bmode == 2) { L2D_DRAW_PIXELS_FAST(1, 0, 2); }
                    else                 { L2D_DRAW_PIXELS_FAST(1, 0, 0); }
                }
            } else {
                if (mrow) {
                    if (bmode == 1)      { L2D_DRAW_PIXELS_FAST(0, 1, 1); }
                    else if (bmode == 2) { L2D_DRAW_PIXELS_FAST(0, 1, 2); }
                    else                 { L2D_DRAW_PIXELS_FAST(0, 1, 0); }
                } else {
                    if (bmode == 1)      { L2D_DRAW_PIXELS_FAST(0, 0, 1); }
                    else if (bmode == 2) { L2D_DRAW_PIXELS_FAST(0, 0, 2); }
                    else                 { L2D_DRAW_PIXELS_FAST(0, 0, 0); }
                }
            }
            xs = fb + 1;
            if (xs > xe) goto next_row;
        }
        if (alpha_is_one) {
            if (mrow) {
                if (bmode == 1)      { L2D_DRAW_PIXELS(1, 1, 1); }
                else if (bmode == 2) { L2D_DRAW_PIXELS(1, 1, 2); }
                else                 { L2D_DRAW_PIXELS(1, 1, 0); }
            } else {
                if (bmode == 1)      { L2D_DRAW_PIXELS(1, 0, 1); }
                else if (bmode == 2) { L2D_DRAW_PIXELS(1, 0, 2); }
                else                 { L2D_DRAW_PIXELS(1, 0, 0); }
            }
        } else {
            if (mrow) {
                if (bmode == 1)      { L2D_DRAW_PIXELS(0, 1, 1); }
                else if (bmode == 2) { L2D_DRAW_PIXELS(0, 1, 2); }
                else                 { L2D_DRAW_PIXELS(0, 1, 0); }
            } else {
                if (bmode == 1)      { L2D_DRAW_PIXELS(0, 0, 1); }
                else if (bmode == 2) { L2D_DRAW_PIXELS(0, 0, 2); }
                else                 { L2D_DRAW_PIXELS(0, 0, 0); }
            }
        }
next_row:
        xL += dxL; uL += duL; vL += dvL;
        xS_ab += dxAB; uS_ab += duAB; vS_ab += dvAB;
        xS_bc += dxBC; uS_bc += duBC; vS_bc += dvBC;
    }
#undef L2D_DRAW_PIXELS
#undef L2D_DRAW_PIXELS_FAST
}

/* Fill a clip-mask coverage buffer with a mask drawable's texture alpha. */
static void hiyori_mask_tri(float x0, float y0, float u0, float v0,
                            float x1, float y1, float u1, float v1,
                            float x2, float y2, float u2, float v2,
                            int alpha_mul, int tex, uint8_t *mbuf,
                            int band_y0, int band_y1)
{
    float ax = x0, ay = y0, au = u0, av = v0;
    float bx = x1, by = y1, bu = u1, bv = v1;
    float cx = x2, cy = y2, cu = u2, cv = v2;
#define SWAPF(p, q) do { float t; t = p; p = q; q = t; } while (0)
    if (ay > by) { SWAPF(ax, bx); SWAPF(ay, by); SWAPF(au, bu); SWAPF(av, bv); }
    if (ay > cy) { SWAPF(ax, cx); SWAPF(ay, cy); SWAPF(au, cu); SWAPF(av, cv); }
    if (by > cy) { SWAPF(bx, cx); SWAPF(by, cy); SWAPF(bu, cu); SWAPF(bv, cv); }
#undef SWAPF

    if (cy - ay < 1e-6f) return;

    int ymin = l2d_ceil_i(ay - 0.5f);
    int ymax = l2d_floor_i(cy - 0.5f);
    if (ymin < 0) ymin = 0;
    if (ymax > s_rh - 1) ymax = s_rh - 1;
    if (ymin < band_y0) ymin = band_y0;   /* clip to this worker's band */
    if (ymax > band_y1) ymax = band_y1;
    if (ymin > ymax) return;

    const int tex_sz = s_tex_sz;
    const float Tf = (float)(tex_sz - 1);
    au *= Tf; av *= Tf; bu *= Tf; bv *= Tf; cu *= Tf; cv *= Tf;

    /* Mask triangles always pass alpha_mul == 255 (see the call site), so the
     * per-pixel "if (!alpha_is_one) a = (a * alpha_mul) >> 8;" that used to be
     * here was dead code; it is folded away instead. */
    (void)alpha_mul;
    float invAC = 1.0f / (cy - ay);
    /* Same hoist as in hiyori_draw_tri(): the short-edge divisors are constant
     * for the whole triangle. */
    const int has_ab = (by > ay);
    const float invAB = has_ab ? (1.0f / (by - ay)) : 0.0f;
    const int has_bc = ((cy - by) >= 1e-6f);
    const float invBC = has_bc ? (1.0f / (cy - by)) : 0.0f;

    for (int y = ymin; y <= ymax; y++) {
        float ty = (float)y + 0.5f;

        float fl = (ty - ay) * invAC;
        float xL = ax + fl * (cx - ax);
        float uL = au + fl * (cu - au);
        float vL = av + fl * (cv - av);

        float xS, uS, vS;
        if (has_ab && ty <= by) {
            float fs = (ty - ay) * invAB;
            xS = ax + fs * (bx - ax);
            uS = au + fs * (bu - au);
            vS = av + fs * (bv - av);
        } else {
            if (!has_bc) continue;
            float fs = (ty - by) * invBC;
            xS = bx + fs * (cx - bx);
            uS = bu + fs * (cu - bu);
            vS = bv + fs * (cv - bv);
        }

        float xl, xr, ul, vl, ur, vr;
        if (xL <= xS) { xl = xL; ul = uL; vl = vL; xr = xS; ur = uS; vr = vS; }
        else          { xl = xS; ul = uS; vl = vS; xr = xL; ur = uL; vr = vL; }

        int xs = l2d_ceil_i(xl - 0.5f);
        int xe = l2d_floor_i(xr - 0.5f);
        if (xs < 0) xs = 0;
        if (xe > s_rw - 1) xe = s_rw - 1;
        if (xs > xe) continue;
        L2D_PROF_N(s_bbox_mask, xe - xs + 1);

        float invw = 1.0f / (xr - xl);
        float dUdx = (ur - ul) * invw;
        float dVdx = (vr - vl) * invw;

        const float F8 = 256.0f;
        int32_t TU = (int32_t)((ul + dUdx * ((float)xs + 0.5f - xl)) * F8);
        int32_t TV = (int32_t)((vl + dVdx * ((float)xs + 0.5f - xl)) * F8);
        int32_t dTU = (int32_t)(dUdx * F8);
        int32_t dTV = (int32_t)(dVdx * F8);

        int rowbase = (y >> 1) * s_mw;
        uint8_t *mrow = &mbuf[rowbase];
        /* Same per-row V flip + row-base hoist as hiyori_draw_tri(): the row
         * pointer is refreshed only when the sampled row changes, so V stays
         * correct on sloped edges while the common dVdx == 0 path still avoids
         * the per-pixel multiply and range tests. */
        int tv_last = (tex_sz - 1) - (TV >> 8);
        if (tv_last < 0) tv_last = 0; else if (tv_last >= tex_sz) tv_last = tex_sz - 1;
        const uint32_t *trow = s_tex[tex] + tv_last * tex_sz;
        /* Leading part of the span where neither UV coordinate needs clamping;
         * the four per-pixel range tests are dropped there and the boundary
         * pixels fall through to the clamped loop below. */
        int fb = -1;
        hiyori_uv_span(TU, dTU, TV, dTV, tex_sz, xs, xe, &fb);
        if (fb >= 0) {
            for (int x = xs; x <= fb; x++) {
                int tv = (tex_sz - 1) - (TV >> 8);
                if (tv != tv_last) { tv_last = tv; trow = s_tex[tex] + tv * tex_sz; }
                int a = L2D_TEX_A(trow[TU >> 8]);
                /* Keep the max, exactly like the clamped loop below: several mask
                 * triangles can land in the same half-resolution cell. */
                if (a > 0) {
                    uint8_t *m = &mrow[x >> 1];
                    if (a > *m) *m = (uint8_t)a;
                }
                TU += dTU; TV += dTV;
            }
            xs = fb + 1;
            if (xs > xe) continue;
        }
        for (int x = xs; x <= xe; x++) {
            int tu = TU >> 8;
            if (tu < 0) tu = 0; else if (tu >= tex_sz) tu = tex_sz - 1;
            int tv = (tex_sz - 1) - (TV >> 8);
            if (tv < 0) tv = 0; else if (tv >= tex_sz) tv = tex_sz - 1;
            if (tv != tv_last) { tv_last = tv; trow = s_tex[tex] + tv * tex_sz; }

            int a = L2D_TEX_A(trow[tu]);
            if (a > 0) {
                uint8_t *m = &mrow[x >> 1];
                if (a > *m) *m = (uint8_t)a;
            }
            TU += dTU; TV += dTV;
        }
    }
}

/* ---------------- animation + render ---------------- */

static void hiyori_set_param(float *vals, int p, float v)
{
    if (p < 0) return;
    float mn = s_pmin[p], mx = s_pmax[p];
    if (v < mn) v = mn;
    if (v > mx) v = mx;
    vals[p] = v;
}

/* Evaluate one motion's curves at time t and apply them (overwriting vals[]
 * params and s_draw[].opacity). loop=1 wraps the final sample to the first
 * for a seamless loop; loop=0 clamps to the final sample.
 *
 * The two s_eval_* filters let the baked idle be applied selectively (only the
 * parameters it really drives), so the procedural idle underneath survives. */
static void hiyori_motion_eval_one(const hiyori_motion_t *m, float *vals, float t, int loop)
{
    if (m->duration <= 0.0f) return;
    if (t < 0.0f) t = 0.0f;
    if (t > m->duration) t = m->duration;

    for (int c = 0; c < m->curve_count; c++) {
        const hiyori_motion_curve_t *mc = &m->curves[c];
        if (mc->count < 2) continue;

        float pos = (t / m->duration) * (float)(mc->count - 1);
        int i0 = (int)pos;
        if (i0 >= (int)mc->count) i0 = (int)mc->count - 1;
        float frac = pos - (float)i0;
        int i1 = i0 + 1;
        if (i1 >= (int)mc->count) i1 = loop ? 0 : (int)mc->count - 1;

        float v = mc->samples[i0] * (1.0f - frac) + mc->samples[i1] * frac;
        if (mc->target == 0) {
            int p = (int)mc->index;
            if (s_eval_skip_params) continue;          /* idle drives nothing visible */
            if (s_eval_only != NULL) {                 /* idle drives this one only */
                if (p < 0 || p >= s_motion_drv_n || !s_eval_only[p]) continue;
            }
            hiyori_set_param(vals, p, v);
        } else if (mc->target == 1) {
            /* Pose selector. In the source .motion3.json a PartOpacity curve is
             * NOT a parameter write: CubismMotion stores it in the part-opacity
             * slot for the part index, and CubismPose::DoFade reads it back to
             * elect which alternate part (e.g. the A or B arm) is visible.
             * Without this, every arm variant draws at once. */
            int pt = (int)mc->index;
            if (s_pose_sel != NULL && pt >= 0 && pt < s_part_n) s_pose_sel[pt] = v;
        } else {
            int d = (int)mc->index;
            if (d >= 0 && d < s_D) s_draw_op[d] = v;
        }
    }
}

/* Fade the tap motion in and out so it does not pop. The reaction clips baked
 * by the tool always run to their end and then hand control back to the idle,
 * which starts at a different phase, so a hard cut is visible. */
#define TAP_FADE_IN   0.18f
#define TAP_FADE_OUT  0.30f

/* Evaluate the baked motions: the idle (index 0) loops as the base layer, and
 * the active tap motion (if any) is layered on top for one shot.
 *
 * `ref` receives the idle-only parameter set, so the caller can cross-fade the
 * tap layer against it. Returns how strongly the tap layer should be blended in
 * (0 = idle only, 1 = fully the tap). The reaction clips always run to their end
 * and the idle restarts at a different phase, so without this the hand-back
 * popped. */

/* Pick new random targets for the pose params, biased toward their defaults. */
static void hiyori_random_pose(void)
{
    for (int i = 0; i < s_pose_n; i++) {
        int p = s_pose_param[i];
        float half = (s_pmax[p] - s_pmin[p]) * 0.35f;
        float t = s_pdef[p] + l2d_rand(-half, half);
        if (t < s_pmin[p]) t = s_pmin[p];
        if (t > s_pmax[p]) t = s_pmax[p];
        s_pose_target[i] = t;
    }
}

/* Evaluate the motion layer at time t.
 *
 * apply_idle selects whether motion 0 (the baked idle) is evaluated as the base
 * layer. It is applied *selectively*: s_eval_only marks the parameters the
 * baked idle really drives, and only those are overwritten, so whatever the
 * caller already wrote into vals (the procedural idle) survives for every other
 * parameter. That is what keeps the model moving even when the baked idle turns
 * out to drive nothing this model exposes.
 *
 * Returns the blend weight for the tap layer, always within [0, 1]. */
static float hiyori_motion_eval(float *vals, float *ref, float t, int apply_idle)
{
    if (s_motion_count == 0) return 1.0f;

    /* base layer: the baked idle loops forever. It is applied selectively — only
     * the parameters it really drives — so the procedural idle the caller
     * already wrote into vals survives for everything else. */
    if (apply_idle) {
        s_eval_only = s_motion_drv;
        s_eval_skip_params = (s_motion_drv == NULL);
        hiyori_motion_eval_one(&s_motions[0], vals, fmodf(t, s_motions[0].duration), 1);
        s_eval_only = NULL;
        s_eval_skip_params = 0;
    }

    /* Snapshot the idle pose so the caller can cross-fade the tap against it. */
    if (ref != NULL) memcpy(ref, vals, sizeof(float) * (size_t)s_P);

    /* overlay: the active tap motion */
    if (s_motion_active < 1 || s_motion_active >= s_motion_count) return 1.0f;

    const hiyori_motion_t *m = &s_motions[s_motion_active];
    /* s_time is reset to 0 whenever a model is switched in, but s_motion_start
     * keeps the old (larger) clock, so a tap that was playing across a model
     * switch would hand the evaluator a negative elapsed time: the clip would
     * be pinned to its first frame and the fade-in weight would come out
     * negative, extrapolating every parameter outside its range (and then
     * getting clamped, which looks like the model froze). Clamp instead. */
    float el = t - s_motion_start;
    if (el < 0.0f) el = 0.0f;

    if (el >= m->duration) {
        /* Hold the final pose while fading out, then release the layer. */
        float over = el - m->duration;
        if (over >= TAP_FADE_OUT) {
            s_motion_active = -1;  /* finished, fall back to idle only */
            return 0.0f;
        }
        hiyori_motion_eval_one(m, vals, m->duration, 0);
        float w = 1.0f - over / TAP_FADE_OUT;
        return w < 0.0f ? 0.0f : (w > 1.0f ? 1.0f : w);
    }

    hiyori_motion_eval_one(m, vals, el, 0);
    float w = (el < TAP_FADE_IN) ? el / TAP_FADE_IN : 1.0f;
    return w < 0.0f ? 0.0f : (w > 1.0f ? 1.0f : w);
}

/* Compute animation parameters, deform the mesh and project to screen coords.
 * Runs single-threaded on the coordinator; the result (s_sx/s_sy) is shared
 * read-only with the rasterizer workers. */
static void hiyori_animate(float dt)
{
    /* Animation parameter scratch buffer, sized to the model's parameter count
     * (allocated once in hiyori_load_from). Previously a fixed vals[256] with a
     * `s_P <= 256` guard, which both overflowed by one for a 256-param model and
     * silently disabled animation for models with more than 256 params. */
    static float *vals = NULL;
    static int    vals_cap = 0;
    static float *ref = NULL;      /* idle-only params, for the tap cross-fade */
    static int    ref_cap = 0;

    if (s_P > vals_cap) {
        float *nv = (float *)realloc(vals, sizeof(float) * (size_t)s_P);
        if (nv == NULL) {
            /* out of memory: fall back to the flat base pose this frame */
            memcpy(s_pos, s_base, (size_t)s_totalVerts * 2 * sizeof(float));
            goto project;
        }
        vals = nv;
        vals_cap = s_P;
    }
    if (s_P > ref_cap) {
        float *nr = (float *)realloc(ref, sizeof(float) * (size_t)s_P);
        if (nr != NULL) { ref = nr; ref_cap = s_P; }
    }

    /* start from parameter defaults, then animate */
    for (int i = 0; i < s_P; i++) vals[i] = s_pdef[i];

    /* Clear this frame's pose selector slots BEFORE evaluating the motion.
     * hiyori_motion_eval() writes every PartOpacity curve into s_pose_sel[],
     * and pose_update() (below) elects one member per group from those values,
     * so the order must be clear -> eval -> update. Clearing after the eval, as
     * this once did, wiped every selector the motion had just written and made
     * every group fall back to member 0 — the model then never switched arm /
     * pen sets. Core keeps these selectors in "not exist" parameter slots that
     * memset to 0 at init and are rewritten by the motion each frame, so a
     * motion that stops driving a curve must not leave the old election sticky. */
    if (s_pose_sel != NULL) memset(s_pose_sel, 0, sizeof(float) * (size_t)s_part_n);

    float t = s_time * s_cfg_speed;

    /* If the model baked an idle motion, replay it (it drives blink, breath,
     * body sway, arms and part opacities — the model's OWN animation). The baked
     * idle is applied *selectively*: it only overwrites the parameters it
     * actually drives (s_motion_drv), so the procedural idle below always runs
     * as a base and the model never freezes on a static pose — which is exactly
     * what happened when the baked idle was trusted wholesale and turned out to
     * drive only part opacities, or parameters this model's table does not
     * expose.
     *
     * The motion layer still has to run while a tap motion is playing even when
     * the idle replay is switched off, or the tap would never advance and never
     * finish. */
    int want_idle = (s_cfg_idle && s_motion_count > 0);

    /* Procedural idle — always the base layer, and also what the tap is mixed
     * against when the baked idle is not in use. */
    {
        /* blink: periodic every ~3s, or triggered by a quick tap */
        float eye;
        if (s_blink_start >= 0.0f) {
            float b = t - s_blink_start;
            if (b < 0.12f)      eye = 1.0f - b / 0.12f;
            else if (b < 0.30f) eye = (b - 0.12f) / 0.18f;
            else { eye = 1.0f; s_blink_start = -1.0f; }
        } else if (s_cfg_blink) {
            float bt = fmodf(t, 3.0f);
            if (bt < 0.12f)      eye = 1.0f - bt / 0.12f;
            else if (bt < 0.30f) eye = (bt - 0.12f) / 0.18f;
            else                 eye = 1.0f;
        } else {
            eye = 1.0f;
        }

        hiyori_set_param(vals, s_p_eyel, eye);
        hiyori_set_param(vals, s_p_eyer, eye);

        /* Head sway as a FRACTION of each parameter's own range. These used to
         * be absolute (0.25 / 0.15 / 0.10), which is invisible on a model whose
         * ParamAngleX/Y/Z span ±30 — the idle then looked completely frozen
         * even though the values were being written every frame. */
        float arx = (s_p_anglex >= 0) ? (s_pmax[s_p_anglex] - s_pmin[s_p_anglex]) : 0.0f;
        float ary = (s_p_angley >= 0) ? (s_pmax[s_p_angley] - s_pmin[s_p_angley]) : 0.0f;
        float arz = (s_p_anglez >= 0) ? (s_pmax[s_p_anglez] - s_pmin[s_p_anglez]) : 0.0f;
        if (s_p_anglex >= 0) {
            hiyori_set_param(vals, s_p_anglex,
                             s_pdef[s_p_anglex] + arx * 0.30f * sinf(t * 0.8f));
        }
        if (s_p_angley >= 0) {
            hiyori_set_param(vals, s_p_angley,
                             s_pdef[s_p_angley] + ary * 0.20f * sinf(t * 1.1f));
        }
        if (s_p_anglez >= 0) {
            hiyori_set_param(vals, s_p_anglez,
                             s_pdef[s_p_anglez] + arz * 0.15f * sinf(t * 0.5f));
        }
        if (s_cfg_breath) {
            float br = (s_p_breath >= 0) ? (s_pmax[s_p_breath] - s_pmin[s_p_breath]) : 0.0f;
            hiyori_set_param(vals, s_p_breath,
                             s_pdef[s_p_breath] + br * 0.5f * (0.5f + 0.5f * sinf(t * 2.0f)));
        }

        /* random idle pose (body/arms/expression), eased in the task loop */
        for (int i = 0; i < s_pose_n; i++) {
            hiyori_set_param(vals, s_pose_param[i], s_pose_cur[i]);
        }
    }

    if (s_motion_count > 0 && (want_idle || s_motion_active >= 1)) {
        /* ref snapshots the base pose (procedural idle, plus the baked idle when
         * it is enabled) so the tap can be cross-faded in without popping. */
        float *base = (ref_cap >= s_P) ? ref : NULL;
        float w = hiyori_motion_eval(vals, base, t, want_idle);
        if (base != NULL && w < 1.0f) {
            if (w <= 0.0f) memcpy(vals, base, sizeof(float) * (size_t)s_P);
            else for (int i = 0; i < s_P; i++)
                vals[i] = base[i] + (vals[i] - base[i]) * w;
        }
    }

    /* normalised touch (-1..1). The head follows as a fraction of its own
     * range so it doesn't slam to its full limit (which swings the hair). */
    float fx = s_t_ay / touchSensitive;   /* -1..1, finger left/right */
    float fy = s_t_ax / touchSensitive;   /* -1..1, finger up/down */

    /* NOTE: this baked model's ParamAngleX/Y are effectively swapped vs. the
     * standard Cubism convention, so s_t_ay (tx, left/right) goes to ParamAngleX
     * and s_t_ax (ty, up/down) goes to ParamAngleY. Touch is layered on top of
     * the idle motion / procedural idle. */
    if (s_p_anglex >= 0) {
        float r = s_pmax[s_p_anglex] - s_pmin[s_p_anglex];
        hiyori_set_param(vals, s_p_anglex, vals[s_p_anglex] + fx * r * 0.3f * s_cfg_follow);
    }
    if (s_p_angley >= 0) {
        float r = s_pmax[s_p_angley] - s_pmin[s_p_angley];
        hiyori_set_param(vals, s_p_angley, vals[s_p_angley] + fy * r * 0.3f * s_cfg_follow);
    }

    /* body and eyes also track the finger, layered on top of the idle pose. */
    if (s_p_bodyx >= 0) {
        float r = s_pmax[s_p_bodyx] - s_pmin[s_p_bodyx];
        hiyori_set_param(vals, s_p_bodyx, vals[s_p_bodyx] + fx * r * 0.07f * s_cfg_follow);
    }
    if (s_p_bodyy >= 0) {
        float r = s_pmax[s_p_bodyy] - s_pmin[s_p_bodyy];
        hiyori_set_param(vals, s_p_bodyy, vals[s_p_bodyy] + fy * r * 0.05f * s_cfg_follow);
    }
    if (s_p_bodyz >= 0) {
        float r = s_pmax[s_p_bodyz] - s_pmin[s_p_bodyz];
        hiyori_set_param(vals, s_p_bodyz, vals[s_p_bodyz] + fx * r * 0.03f * s_cfg_follow);
    }
    if (s_p_eyeballx >= 0) {
        float r = s_pmax[s_p_eyeballx] - s_pmin[s_p_eyeballx];
        hiyori_set_param(vals, s_p_eyeballx, vals[s_p_eyeballx] + fx * r * 0.2f * s_cfg_follow);
    }
    if (s_p_eyebally >= 0) {
        float r = s_pmax[s_p_eyebally] - s_pmin[s_p_eyebally];
        hiyori_set_param(vals, s_p_eyebally, vals[s_p_eyebally] + fy * r * 0.2f * s_cfg_follow);
    }

    /* Reset this frame's drawable opacities from the baked rest values, let
     * the pose machine elect the visible member of each alternate-part group
     * (e.g. the A or B arm), then deform. CubismPoseUpdater runs at
     * CubismUpdateOrder_Pose: after the motion curves, before the mesh update.
     * The selectors were already cleared at the top of this function, before
     * hiyori_motion_eval() wrote them. */
    for (int d = 0; d < s_D; d++) {
        int pi = s_draw_op_param[d];
        if (pi >= 0) {
            /* v3: the driver curve replaces the baked static opacity. The five
             * control points are evenly spaced over the driver's own [min,max],
             * matching Core's transfer-function sampling. */
            float span = s_pmax[pi] - s_pmin[pi];
            float t = span > 0.0f ? (vals[pi] - s_pmin[pi]) / span : 0.0f;
            if (t < 0.0f) t = 0.0f; else if (t > 1.0f) t = 1.0f;
            t *= 4.0f;
            int i0 = (int)t;
            if (i0 > 3) i0 = 3;
            float f = t - (float)i0;
            const float *cp = &s_draw_op_cp[d * 5];
            float op = cp[i0] * (1.0f - f) + cp[i0 + 1] * f;
            s_draw_op[d] = op < 0.0f ? 0.0f : (op > 1.0f ? 1.0f : op);
        } else {
            s_draw_op[d] = s_draw[d].opacity;
        }
    }
    pose_update(vals, dt);

    /* Opacity is final now: pre-scale to 0..255 once per frame so the two
     * rasterizer workers do not each repeat a float multiply + int convert for
     * every drawable. Must stay after pose_update(), which multiplies s_draw_op[]. */
    for (int d = 0; d < s_D; d++) {
        int a = (int)(s_draw_op[d] * 255.0f);
        s_draw_op255[d] = (a < 0) ? 0 : ((a > 255) ? 255 : a);
    }

    /* deform: pos = base + sum(param * weight) */
    L2D_PROF_T0(t0);
    memcpy(s_pos, s_base, (size_t)s_totalVerts * 2 * sizeof(float));
    for (int p = 0; p < s_P; p++) {
        float v = vals[p];
        if (v == 0.0f) continue;
        if (s_v5) {
            int nk = s_w_nk[p];
            const float *kf = s_w_key + s_w_koff[p];
            int ia = 0, ib = 0;
            float t = 0.0f;
            if (nk >= 2) {
                ib = 1;
                while (ib < nk - 1 && v >= kf[ib]) ib++;
                ia = ib - 1;
                float ka = kf[ia], kb = kf[ib];
                t = (kb > ka) ? (v - ka) / (kb - ka) : 0.0f;
                if (t < 0.0f) t = 0.0f; else if (t > 1.0f) t = 1.0f;
            }
            float sc = s_pprobe[p];
            float fa = sc * (1.0f - t), fb = sc * t;
            const int16_t *base_dq = s_w_dq + (size_t)s_w_dqoff[p] * 2;
            for (int e = s_w_off[p]; e < s_w_off[p + 1]; e++) {
                const int16_t *dq = base_dq + (size_t)(e - s_w_off[p]) * (size_t)nk * 2;
                uint32_t vi = s_w_vert[e];
                if ((int)vi >= s_totalVerts) continue;   /* never index past s_pos */
                s_pos[vi * 2 + 0] += fa * (float)dq[ia] + fb * (float)dq[ib];
                s_pos[vi * 2 + 1] += fa * (float)dq[nk + ia] + fb * (float)dq[nk + ib];
            }
            continue;
        }
        if (s_v3) {
            float pr = s_pprobe[p];
            if (pr != 1.0f) {
                v = (pr != 0.0f) ? v / pr : 0.0f;
            }
        }
        for (int e = s_w_off[p]; e < s_w_off[p + 1]; e++) {
            uint32_t vi = s_w_vert[e];
            if ((int)vi >= s_totalVerts) continue;
            s_pos[vi * 2 + 0] += v * s_w_dx[e];
            s_pos[vi * 2 + 1] += v * s_w_dy[e];
        }
    }
    L2D_PROF_END(s_t_deform, t0);

project:
    /* project to screen (upright into the 480x800 portrait framebuffer) and
     * track the character bbox in the same pass: the loop already has every
     * vertex in registers, so the four min/max comparisons are nearly free
     * compared with the cost of finding the bounds some other way. */
    {
        float minx = 1e30f, maxx = -1e30f, miny = 1e30f, maxy = -1e30f;
        for (int i = 0; i < s_totalVerts; i++) {
            float mx = s_pos[i * 2 + 0];
            float my = s_pos[i * 2 + 1];
            float sx = (mx * s_scale + s_ox) * s_prj_x;
            float sy = (s_oy - my * s_scale) * s_prj_y;
            s_sx[i] = sx;
            s_sy[i] = sy;
            if (sx < minx) minx = sx;
            if (sx > maxx) maxx = sx;
            if (sy < miny) miny = sy;
            if (sy > maxy) maxy = sy;
        }
        /* A fully off-screen or empty model must still produce a usable box,
         * otherwise the clamp below would narrow a clear to nothing while the
         * stale pixels stay behind. Clamp to the framebuffer, then round out. */
        if (maxx < minx || maxy < miny) {
            s_char_x0 = 0; s_char_y0 = 0;
            s_char_x1 = s_rw - 1; s_char_y1 = s_rh - 1;
        } else {
            int x0 = l2d_floor_i(minx) - 1;
            int y0 = l2d_floor_i(miny) - 1;
            int x1 = l2d_ceil_i(maxx) + 1;
            int y1 = l2d_ceil_i(maxy) + 1;
            if (x0 < 0) x0 = 0;
            if (y0 < 0) y0 = 0;
            if (x1 > s_rw - 1) x1 = s_rw - 1;
            if (y1 > s_rh - 1) y1 = s_rh - 1;
            if (y0 > y1 || x0 > x1) {
                /* model entirely outside the framebuffer */
                s_char_x0 = 0; s_char_y0 = 0;
                s_char_x1 = s_rw - 1; s_char_y1 = s_rh - 1;
            } else {
                s_char_x0 = x0; s_char_y0 = y0;
                s_char_x1 = x1; s_char_y1 = y1;
            }
        }
    }
}

/* Estimate per-scanline rasterisation work from the projected triangles and
 * return the row that splits the work roughly 50/50. The head/hair region has
 * far more (and smaller) triangles than the body, so a fixed 50/50 or
 * bbox-midpoint split leaves one core doing almost all of the work.
 *
 * This walks every triangle of every visible drawable, so it is not free. The
 * model pose only drifts slowly between frames, so the split is cached and
 * recomputed every WORK_SPLIT_PERIOD frames (and whenever the resolution or
 * the loaded model changed). A stale split never affects the image: the two
 * bands always tile [0, s_rh-1] exactly, only the work balance shifts. */
#define WORK_SPLIT_PERIOD 16

/* Wall time of the most recent raster of each band, in microseconds. Written by
 * the workers, read by the coordinator to keep the split point balanced (see
 * hiyori_split_adjust). Plain statics: each slot has exactly one writer and the
 * coordinator reads only after both completion semaphores have been taken. */
/* Per-band cost used by the split-point feedback loop: the dispatch-to-complete
 * wall clock, wake-up latency included, because that is what actually bounds
 * the frame. */
static volatile uint32_t s_band_us[2] = {0, 0};
/* Timestamp taken by the coordinator just before it notifies the workers. */
static volatile int64_t s_band_dispatch_us = 0;

static int hiyori_work_split(void)
{
    static int cached = -1;
    static int age = 0;
    static int cached_rh = -1;

    if (cached >= 0 && cached_rh == s_rh && age < WORK_SPLIT_PERIOD) {
        age++;
        return cached;
    }
    age = 0;

    memset(s_row_work, 0, sizeof(s_row_work));

    for (int oi = 0; oi < s_D; oi++) {
        int d = s_order[oi];
        hiyori_drawable_t *dr = &s_draw[d];
        if ((int)(s_draw_op[d] * 255.0f) <= 0) continue;

        for (int i = 0; i < dr->icount; i += 3) {
            int va = dr->vbase + s_idx[dr->ibase + i + 0];
            int vb = dr->vbase + s_idx[dr->ibase + i + 1];
            int vc = dr->vbase + s_idx[dr->ibase + i + 2];

            float y0 = s_sy[va], y1 = s_sy[vb], y2 = s_sy[vc];
            float x0 = s_sx[va], x1 = s_sx[vb], x2 = s_sx[vc];

            float ymin = y0, ymax = y0;
            if (y1 < ymin) ymin = y1;
            if (y1 > ymax) ymax = y1;
            if (y2 < ymin) ymin = y2;
            if (y2 > ymax) ymax = y2;

            int r0 = l2d_floor_i(ymin); if (r0 < 0) r0 = 0;
            int r1 = l2d_ceil_i(ymax);  if (r1 > s_rh - 1) r1 = s_rh - 1;
            if (r0 > r1) continue;

            /* cost per scanline is roughly the horizontal span; distribute the
             * triangle's work evenly across its scanlines. */
            float area = fabsf((x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0));
            uint32_t w = (uint32_t)(area / ((float)(r1 - r0 + 1))) + 1u;
            for (int r = r0; r <= r1; r++) s_row_work[r] += w;
        }
    }

    uint64_t total = 0;
    for (int r = 0; r < s_rh; r++) total += s_row_work[r];

    int split;
    if (total == 0) {
        split = s_rh / 2;
    } else {
        uint64_t half = total / 2, acc = 0;
        split = s_rh / 2;
        for (int r = 0; r < s_rh; r++) {
            acc += s_row_work[r];
            if (acc >= half) {
                split = r;
                break;
            }
        }
        if (split < 1) split = 1;
        if (split > s_rh - 2) split = s_rh - 2;
    }

    cached = split;
    cached_rh = s_rh;
    return split;
}

/* Adaptive split correction.
 *
 * hiyori_work_split() estimates per-scanline cost from triangle area, but the
 * real per-row cost varies with texture cache behaviour and, more importantly,
 * the two cores are not equally available: CPU 0 also runs the WiFi/lwIP and
 * audio stacks while CPU 1 shares with the LVGL render thread. The static
 * estimate therefore under-loads one core and the frame ends up gated by it.
 *
 * Rather than trying to model that, measure it: keep the observed wall time of
 * each band and steer the split point until both bands finish at the same time.
 * The estimate is a good starting point and the correction only nudges it, so a
 * mis-estimate slows convergence for a few frames but never breaks correctness
 * (the two bands always cover [0, s_rh-1] exactly). */
static int hiyori_split_adjust(int split)
{
    /* Persistent bias in rows, added on top of the area-weighted estimate.
     * Measured: CPU 0's band costs ~2x per row what CPU 1's does (CPU 0 also
     * carries WiFi/lwIP/audio), so the equal-work estimate is off by a lot and a
     * fixed correction never converges. */
    static int bias = 0;
    static int bias_rh = -1;
    static uint32_t ew[2] = {0, 0};   /* EMA of each band's wall time */

    const int min_rows = 32;
    const int lo_lim = min_rows;
    const int hi_lim = s_rh - 1 - min_rows;

    if (bias_rh != s_rh) {            /* geometry changed: rows are not comparable */
        bias_rh = s_rh;
        bias = 0;
        ew[0] = ew[1] = 0;
    }

    /* Fold this frame's measurements into the averages so a one-off stall does
     * not swing the split point. */
    for (int i = 0; i < 2; i++) {
        uint32_t v = s_band_us[i];
        s_band_us[i] = 0;
        if (v == 0) continue;
        ew[i] = (ew[i] == 0) ? v : (ew[i] - (ew[i] >> 3) + (v >> 3));
    }

    if (ew[0] && ew[1]) {
        /* Steer the split toward the slower core, scaled by the imbalance. A
         * balanced frame still moves one row per update so the loop keeps
         * hunting instead of freezing on a stale estimate. */
        uint32_t lo = ew[0] < ew[1] ? ew[0] : ew[1];
        uint32_t hi = ew[0] < ew[1] ? ew[1] : ew[0];
        int move = (int)(((uint64_t)(hi - lo) * 16u) / (hi + lo));
        if (move < 1) move = 1;
        if (ew[0] > ew[1]) bias -= move;   /* CPU 0 slower -> hand it fewer rows */
        else               bias += move;
    }

    /* Clamp the bias, not the result, so the accumulator never winds up past a
     * limit it cannot recover from. */
    if (bias < lo_lim - split) bias = lo_lim - split;
    if (bias > hi_lim - split) bias = hi_lim - split;

    return split + bias;
}

/* Recompute the per-row colours of the animated "video" background. */
static void hiyori_update_anim_rows(void)
{
    /* The rasterizer only reads s_anim_row[y * s_rscale], so at reduced
     * render resolutions most rows are never sampled. Computing all RB_H rows
     * costs 3 * RB_H sinf() calls every frame; only compute the sampled ones.
     *
     * The three channels are the same sine 120 deg apart and consecutive rows
     * are a fixed phase step apart, so instead of one sinf() per channel per
     * row we evaluate sin/cos once for the first row and then rotate the
     * (sin, cos) pair with the step's rotation matrix. That turns ~2400
     * transcendentals per frame into 4. The pair is re-seeded from sinf/cosf
     * every frame, so the recurrence's rounding error cannot accumulate. */
    float t = s_time;
    int step = s_rscale > 0 ? s_rscale : 1;
    const float dph = (float)step * (6.2832f / 220.0f);
    const float sd = sinf(dph), cd = cosf(dph);
    const float c120 = -0.5f, s120 = 0.86602540f;
    float sp = sinf(t * 0.35f), cp = cosf(t * 0.35f);

    for (int y = 0; y < RB_H; y += step) {
        float s2 = sp * c120 + cp * s120;   /* +120 deg */
        float s3 = sp * c120 - cp * s120;   /* +240 deg */
        int r = (int)(127.5f + 127.0f * sp);
        int g = (int)(127.5f + 127.0f * s2);
        int b = (int)(127.5f + 127.0f * s3);
        s_anim_row[y] = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));

        float ns = sp * cd + cp * sd;
        cp = cp * cd - sp * sd;
        sp = ns;
    }
}

/* Rasterize the whole model (background + masks + drawables, back-to-front)
 * into scanlines [y0, y1] inclusive. Called by both workers with disjoint
 * bands and once single-threaded at boot. */

static void hiyori_rasterize_band(int y0, int y1)
{
    /* paint the selected background into this band (the character is then
     * alpha-blended over it) */
    L2D_PROF_T0(tc0);
    if (s_anim_bg) {
        /* Animated "video" background: fill the band with the per-row gradient
         * colours the coordinator recomputed this frame. The coordinator forces
         * a full-screen clear while this path is active (the gradient rows are
         * only regenerated on a full repaint), but respect s_clr_x0/x1 anyway
         * so a partial rect can never leave stale gradient colours behind. */
        for (int y = y0; y <= y1; y++) {
            if (y < s_clr_y0 || y > s_clr_y1) continue;
            uint16_t c = s_anim_row[y * s_rscale];
            uint16_t *row = &s_fb[y * s_rw];
            int xa = s_clr_x0, xb = s_clr_x1;
            if (xa == 0 && xb == s_rw - 1) {
                /* one 32-bit store per two pixels: halve the store count */
                uint32_t c2 = ((uint32_t)c << 16) | (uint32_t)c;
                uint32_t *row32 = (uint32_t *)row;
                int x = 0;
                for (; x + 1 < s_rw; x += 2) row32[x >> 1] = c2;
                if (x < s_rw) row[x] = c;
            } else {
                for (int x = xa; x <= xb; x++) row[x] = c;
            }
        }
    } else {
        const uint16_t *bg = s_bg;
        int cy0 = y0 > s_clr_y0 ? y0 : s_clr_y0;
        int cy1 = y1 < s_clr_y1 ? y1 : s_clr_y1;
        if (bg != NULL) {
            if (s_rscale == 1) {
                /* At full resolution the destination rows are RB_W apart and so
                 * are the source rows, so a full-width clear is one contiguous
                 * block: collapse the per-scanline memcpy() calls (up to 400
                 * per band per frame) into a single call. */
                if (s_clr_x0 == 0 && s_clr_x1 == s_rw - 1) {
                    if (cy0 <= cy1) {
                        memcpy(&s_fb[cy0 * s_rw], &bg[cy0 * s_rw],
                               (size_t)(cy1 - cy0 + 1) * (size_t)s_rw * 2);
                    }
                } else {
                    for (int y = cy0; y <= cy1; y++) {
                        memcpy(&s_fb[y * s_rw + s_clr_x0],
                               &bg[y * s_rw + s_clr_x0],
                               (size_t)(s_clr_x1 - s_clr_x0 + 1) * 2);
                    }
                }
            } else {
                /* nearest-neighbour downscale of the 480x800 background */
                for (int y = cy0; y <= cy1; y++) {
                    const uint16_t *brow = &bg[y * s_rscale * RB_W];
                    uint16_t *row = &s_fb[y * s_rw + s_clr_x0];
                    for (int x = s_clr_x0; x <= s_clr_x1; x++) {
                        row[x - s_clr_x0] = brow[x * s_rscale];
                    }
                }
            }
        } else {
            uint16_t solid = 0x1082; /* dark slate fallback */
            /* Two pixels per store: halves the store count for the whole
             * fallback fill, same trick as the animated-gradient path above. */
            uint32_t solid2 = ((uint32_t)solid << 16) | (uint32_t)solid;
            for (int y = cy0; y <= cy1; y++) {
                uint16_t *row = &s_fb[y * s_rw + s_clr_x0];
                int n = s_clr_x1 - s_clr_x0 + 1;
                int x = 0;
                uint32_t *row32 = (uint32_t *)row;
                for (; x + 1 < n; x += 2) row32[x >> 1] = solid2;
                if (x < n) row[x] = solid;
            }
        }
    }
    L2D_PROF_END(s_t_clear, tc0);

    /* "null" boot state: no model loaded yet — paint the background only and
     * skip all character/mask rasterization until a model is applied. */
    if (s_no_model) return;

    /* clear and fill clip-mask coverage buffers. Clear only the union of the
     * mask's own bbox and the bbox of every drawable it clips: a clipped
     * drawable (e.g. a moving iris) can extend beyond the mask's own bounds,
     * and those pixels must read a cleared mask value, not stale data. */
    L2D_PROF_T0(tm0);
    for (int k = 0; k < s_K; k++) {
        hiyori_drawable_t *mr = &s_draw[s_mask_drawable[k]];

        float bx0 = 1e9f, bx1 = -1e9f, by0 = 1e9f, by1 = -1e9f;
        for (int v = 0; v < mr->vcount; v++) {
            float sx = s_sx[mr->vbase + v];
            float sy = s_sy[mr->vbase + v];
            if (sx < bx0) bx0 = sx; if (sx > bx1) bx1 = sx;
            if (sy < by0) by0 = sy; if (sy > by1) by1 = sy;
        }
        if (s_mask_users != NULL) {
            for (int ui = s_mask_ubase[k]; ui < s_mask_ubase[k + 1]; ui++) {
                const hiyori_drawable_t *ud = &s_draw[s_mask_users[ui]];
                for (int v = 0; v < ud->vcount; v++) {
                    float sx = s_sx[ud->vbase + v];
                    float sy = s_sy[ud->vbase + v];
                    if (sx < bx0) bx0 = sx; if (sx > bx1) bx1 = sx;
                    if (sy < by0) by0 = sy; if (sy > by1) by1 = sy;
                }
            }
        } else {
            /* reverse map unavailable (OOM) — fall back to the original scan */
            for (int d2 = 0; d2 < s_D; d2++) {
                const hiyori_drawable_t *ud = &s_draw[d2];
                if (ud->mask_count <= 0 || mask_slot(ud->mask[0]) != k) continue;
                for (int v = 0; v < ud->vcount; v++) {
                    float sx = s_sx[ud->vbase + v];
                    float sy = s_sy[ud->vbase + v];
                    if (sx < bx0) bx0 = sx; if (sx > bx1) bx1 = sx;
                    if (sy < by0) by0 = sy; if (sy > by1) by1 = sy;
                }
            }
        }
        int cx0 = l2d_floor_i(bx0); if (cx0 < 0) cx0 = 0;
        int cx1 = l2d_ceil_i(bx1);  if (cx1 > s_rw - 1) cx1 = s_rw - 1;
        int cy0 = l2d_floor_i(by0); if (cy0 < y0) cy0 = y0;
        int cy1 = l2d_ceil_i(by1);  if (cy1 > y1) cy1 = y1;
        if (cx0 > cx1 || cy0 > cy1) continue;
        /* Coverage buffers are MASK_W x MASK_H, i.e. half resolution in BOTH
         * axes, and hiyori_mask_tri() samples them with rowbase = (y>>1)*s_mw.
         * Every scanline y this clip can touch lies in [cy0, cy1], so the
         * buffer rows it can touch are exactly [cy0>>1, cy1>>1]. That range is
         * contiguous, so the whole coverage patch is wiped with a single
         * memset() instead of one memset() per screen scanline (which issued
         * up to two identical calls for each buffer row). */
        const int mx0 = cx0 >> 1, mx1 = cx1 >> 1;
        const int my0 = cy0 >> 1, my1 = cy1 >> 1;
        memset(&s_mask_buf[k][(size_t)my0 * s_mw + mx0], 0,
               (size_t)(mx1 - mx0 + 1) * (size_t)(my1 - my0 + 1));

        /* Clip masks are always active regardless of their baked opacity:
         * the eye-opening masks (D_PSD_35/36) bake with opacity 0 (they are
         * invisible art) but must still define the clip region, so the iris
         * is hidden when the eyelid closes during a blink. */
        int am = 255;
        for (int i = 0; i < mr->icount; i += 3) {
            int a = s_idx[mr->ibase + i + 0];
            int b = s_idx[mr->ibase + i + 1];
            int c = s_idx[mr->ibase + i + 2];
            int va = mr->vbase + a, vb = mr->vbase + b, vc = mr->vbase + c;
            hiyori_mask_tri(s_sx[va], s_sy[va], s_uv[va * 2 + 0], s_uv[va * 2 + 1],
                            s_sx[vb], s_sy[vb], s_uv[vb * 2 + 0], s_uv[vb * 2 + 1],
                            s_sx[vc], s_sy[vc], s_uv[vc * 2 + 0], s_uv[vc * 2 + 1],
                            am, mr->tex, s_mask_buf[k], y0, y1);
        }
    }
    L2D_PROF_END(s_t_mask, tm0);

    /* draw back-to-front */
    L2D_PROF_T0(tt0);
    for (int oi = 0; oi < s_D; oi++) {
        int d = s_order[oi];
        hiyori_drawable_t *dr = &s_draw[d];
        int alpha_mul = s_draw_op255[d];
        if (alpha_mul <= 0) continue;

        /* Apply clip masks so the iris/pupil is hidden when the eye blinks
         * (the eye-opening masks D_PSD_35/36 deform with the blink parameter,
         * shrinking the visible region). Mask drawables that are also visible
         * art (e.g. the torso D_PSD_04) are still drawn, matching the host. */
        const uint8_t *mask = NULL;
        int inverted = 0;
        if (dr->mask_count > 0) {
            /* dr->mask_k is the slot cached at load time; only valid when the
             * reverse map was built. On OOM fall back to the linear scan. */
            int k = (s_mask_users != NULL) ? dr->mask_k : mask_slot(dr->mask[0]);
            if (k >= 0) {
                mask = s_mask_buf[k];
                inverted = (dr->flags & CFLAG_INVERTED_MASK) ? 1 : 0;
            }
        }

        for (int i = 0; i < dr->icount; i += 3) {
            int a = s_idx[dr->ibase + i + 0];
            int b = s_idx[dr->ibase + i + 1];
            int c = s_idx[dr->ibase + i + 2];
            int va = dr->vbase + a, vb = dr->vbase + b, vc = dr->vbase + c;
            hiyori_draw_tri(s_sx[va], s_sy[va], s_uv[va * 2 + 0], s_uv[va * 2 + 1],
                            s_sx[vb], s_sy[vb], s_uv[vb * 2 + 0], s_uv[vb * 2 + 1],
                            s_sx[vc], s_sy[vc], s_uv[vc * 2 + 0], s_uv[vc * 2 + 1],
                            alpha_mul, dr->blend, dr->tex, mask, inverted, y0, y1);
        }
    }
    L2D_PROF_END(s_t_tris, tt0);
}

/* Single-threaded render used at boot (before the workers exist). */
static void hiyori_render(void)
{
    hiyori_animate(1.0f / 30.0f);
    hiyori_rasterize_band(0, s_rh - 1);
}

/* Rasterizer worker: draw its band, flush it to PSRAM, signal completion. */
static void hiyori_worker(void *arg)
{
    int id = (int)(uintptr_t)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        /* Measure from the coordinator's dispatch stamp, not from here: the
         * notify wake-up latency is part of the band's critical path. */
        const int64_t tb_dispatch = s_band_dispatch_us;

        hiyori_rasterize_band(s_worker_y0[id], s_worker_y1[id]);
        /* A full-resolution row is 1920 B (15 x 128) and s_fb is 128-byte
         * aligned, so band starts are cache-line aligned and the fast path is
         * safe. Reduced-resolution modes use narrower rows; keep UNALIGNED. */
        esp_cache_msync(&s_fb[s_worker_y0[id] * s_rw],
                        (size_t)(s_worker_y1[id] - s_worker_y0[id] + 1) * s_rw * 2,
                        ESP_CACHE_MSYNC_FLAG_DIR_C2M |
                        (((size_t)s_rw * 2) % 128 ? ESP_CACHE_MSYNC_FLAG_UNALIGNED : 0));
        /* Include the worker's own flush: the coordinator cannot proceed until
         * both the rasterise and the write-back are done. */
        s_band_us[id] = (uint32_t)(esp_timer_get_time() - tb_dispatch);
        xSemaphoreGive(s_done_sem);
    }
}

static void hiyori_apply_switch(void);
static void hiyori_apply_bg_switch(void);
static void hiyori_apply_resolution(void);
static void hiyori_upscale(uint16_t *dst, const uint16_t *src);

static void hiyori_task(void *arg)
{
    (void)arg;
    int64_t prev_us = esp_timer_get_time();
    for (;;) {
        /* apply a queued model switch (e.g. from the SD card) before rendering */
        if (s_switch_pending) {
            s_switch_pending = 0;
            hiyori_apply_switch();
            prev_us = esp_timer_get_time();   /* avoid a huge dt after the stall */
        }

        /* Pick the buffer to render into. With three buffers the rule is
         * simply "not the one on screen and not the one LVGL still owns", so
         * the loop usually has a free buffer and does not wait at all.
         *
         * It only has to wait in the degenerate case where both other buffers
         * are reserved (a consumer that has not acked for a whole refresh). The
         * wait is then bounded twice, earlier bound wins: the period budget
         * measured from the last handoff (s_disp_done_us), and a hard cap on
         * this particular wait. On timeout the *oldest* reserved buffer (the
         * one on screen, i.e. the previous frame) is recycled: dropping a frame
         * the panel has already shown costs one repeated pose, while rendering
         * into the buffer LVGL is mid-flush costs tearing. */
        {
            const int64_t wait_start = esp_timer_get_time();
            for (;;) {
                if (s_render_idx != s_disp_idx && s_render_idx != s_held_idx) break;
                const int next = (s_render_idx + 1) % 3;
                if (next != s_disp_idx && next != s_held_idx) {
                    s_render_idx = next;
                    break;
                }
                const int64_t now = esp_timer_get_time();
                if ((now - wait_start) > L2D_FRAME_WAIT_CAP_US) break;
                if ((now - s_disp_done_us) > L2D_FRAME_BUDGET_US) break;
                vTaskDelay(1);
            }
            if (s_render_idx == s_disp_idx || s_render_idx == s_held_idx) {
                /* both other buffers reserved: steal the on-screen one */
                s_render_idx = s_disp_idx;
            }
        }

        /* NOTE: do NOT re-base prev_us here. prev_us is the timestamp taken just
         * before the previous frame was rasterised, so measuring against it
         * yields the real wall-clock duration of a whole frame (rasterise + the
         * ack wait above + the touch poll). Re-basing it at this point made dt
         * cover only the few microseconds between the ack and the sample, which
         * advanced s_time at roughly 1/600 of real time: the procedural idle and
         * every baked motion looked frozen while touch tracking (which uses
         * instantaneous values, not s_time) still worked. */

        /* apply a queued SD-card background switch */
        if (s_bg_sd_pending) {
            s_bg_sd_pending = 0;
            hiyori_apply_bg_switch();
            prev_us = esp_timer_get_time();
        }

        /* apply a queued resolution change */
        if (s_res_pending) {
            s_res_pending = 0;
            hiyori_apply_resolution();
            prev_us = esp_timer_get_time();
        }

        /* render into the buffer that is NOT currently being read by LVGL,
         * then publish it (double buffering avoids tearing). Reduced-resolution
         * modes rasterise into the scratch buffer and upscale afterwards. */
        s_fb = (s_rscale > 1) ? s_rb : s_disp_buf[s_render_idx];

        /* advance the animation clock by real elapsed time so the motion runs
         * at its intended speed regardless of how long each frame takes to
         * rasterize (previously fixed 0.033/frame made it ~30% speed). */
        int64_t now_us = esp_timer_get_time();
        float dt = (float)(now_us - prev_us) / 1000000.0f;
        prev_us = now_us;
        if (dt < 0.0f) dt = 0.0f;
        if (dt > 0.25f) dt = 0.25f;   /* clamp long stalls (e.g. first frame) */
        s_time += dt;

        /* Consume the latest touch sample published by LVGL. */
        L2D_PROF_T0(tt0);
        int touch_down;
        int touch_x;
        int touch_y;
        portENTER_CRITICAL(&s_touch_input_mux);
        touch_down = s_touch_input_down;
        touch_x = s_touch_input_x;
        touch_y = s_touch_input_y;
        portEXIT_CRITICAL(&s_touch_input_mux);

        {
            int lw = RB_W;
            int lh = RB_H;
            if (touch_down) {
                int tx = touch_x;
                int ty = touch_y;
                {
                    if (!s_touch_down) {
                        s_touch_down = 1;
                        s_touch_down_t = s_time;
                    }
                    /* touch x/y -> head angles.
                     *   x (tx) = screen left/right -> s_t_ay -> ParamAngleX
                     *   y (ty) = screen up/down    -> s_t_ax -> ParamAngleY
                     * Sign convention tuned so the head FOLLOWS the finger. */
                    float sens = touchSensitive * s_cfg_touch;
                    s_t_ay = ((float)tx - lw * 0.5f) / (lw * 0.5f) * sens;   /* left/right look */
                    s_t_ax = -((float)ty - lh * 0.5f) / (lh * 0.5f) * sens;  /* up/down look */
                }
            } else if (s_touch_down) {
                s_touch_down = 0;
                /* Generous window: the panel is polled from the render loop, so
                 * a quick tap can span several frames. */
                if (s_time - s_touch_down_t < 0.6f) {
                    /* quick tap -> play a random tap motion; fall back to a
                     * blink + pose change when the model has no tap motions */
                    if (!hiyori_motion_play_tap(s_time * s_cfg_speed)) {
                        s_blink_start = s_time;
                        hiyori_random_pose();
                        s_pose_timer = l2d_rand(2.5f, 6.0f);
                    }
                }
            }
            if (!s_touch_down) {
                s_t_ax *= 0.85f;
                s_t_ay *= 0.85f;
                if (fabsf(s_t_ax) < 0.05f) s_t_ax = 0.0f;
                if (fabsf(s_t_ay) < 0.05f) s_t_ay = 0.0f;
            }
        }
        L2D_PROF_END(s_t_touch, tt0);

        /* ease the random pose toward its target, and roll a new pose when the
         * timer expires (or a tap triggers one) */
        {
            float k = 1.0f - expf(-dt * 2.0f);
            for (int i = 0; i < s_pose_n; i++) {
                s_pose_cur[i] += (s_pose_target[i] - s_pose_cur[i]) * k;
            }
            s_pose_timer -= dt;
            if (s_pose_timer <= 0.0f) {
                hiyori_random_pose();
                s_pose_timer = l2d_rand(2.5f, 6.0f);
            }
        }

        /* occasionally play a random tap motion on its own (not while the
         * finger is down or while a tap motion is already playing) */
        if (s_cfg_autotap && s_motion_count > 1 && !s_touch_down && s_motion_active < 0) {
            s_motion_timer -= dt;
            if (s_motion_timer <= 0.0f) {
                hiyori_motion_play_tap(s_time * s_cfg_speed);
                s_motion_timer = l2d_rand(8.0f, 16.0f);
            }
        }

        /* deform + project on this core, then flush the screen coords so the
         * worker on the other core sees them before we start both bands.
         * Skipped in the "null" boot state (no model loaded yet). */
        if (!s_no_model) {
            hiyori_animate(dt);
            esp_cache_msync(s_sx, (size_t)s_totalVerts * sizeof(float),
                            ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
            esp_cache_msync(s_sy, (size_t)s_totalVerts * sizeof(float),
                            ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
        }

        /* snapshot the selected background so both workers use the same one */
        int bi = s_bg_idx % BG_TOTAL;
        if (s_bg_sd_active && s_bg_sd != NULL) {
            s_anim_bg = 0;
            s_bg = s_bg_sd;
        } else if (s_bg_none) {
            s_anim_bg = 0;
            s_bg = NULL;
        } else if (bi < L2D_BG_COUNT) {
            /* Index-based slot: the bitmaps were dropped from flash, so this
             * renders the solid fallback rather than an embedded scene. */
            s_anim_bg = 0;
            s_bg = NULL;
        } else {
            s_anim_bg = 1;
            s_bg = NULL;
            hiyori_update_anim_rows();
        }

        /* when the background switched, fully repaint BOTH back-buffers with
         * the new background (one buffer per frame) so no stale pixels from
         * the previous background remain outside the character bbox. */
        if (s_bg_idx != s_last_bg_idx) {
            s_last_bg_idx = s_bg_idx;
            s_full_repaint = 2;
        }

        /* Pick the clear rectangle for this frame.
         *
         * Clearing all 480x800 pixels costs ~14 ms of the ~50 ms frame, yet the
         * character occupies only part of it. We only need the background to be
         * fresh underneath the pixels the character is about to blend onto —
         * everything else still holds the correct background from the frame that
         * used this same buffer two frames ago.
         *
         * `s_render_idx` alternates every frame, so the buffer we are writing now
         * was last used two frames ago and still holds that frame's character.
         * Clearing only the new bbox would leave the old pose behind, so the
         * rectangle is the union of the current bbox and the bbox recorded for
         * this buffer. A buffer whose recorded bbox is "unset" (-1) has unknown
         * contents and forces a full clear.
         *
         * The full-screen paths stay: an animated gradient regenerates its rows
         * only on a full repaint, a downscaled background is written through a
         * different code path, and a background switch has to erase the previous
         * image everywhere. */
        int full = (s_full_repaint > 0) || s_anim_bg || (s_rscale > 1) ||
                   s_no_model;
        if (full) {
            s_clr_x0 = 0; s_clr_y0 = 0;
            s_clr_x1 = s_rw - 1; s_clr_y1 = s_rh - 1;
            if (s_full_repaint > 0) s_full_repaint--;
            /* Remember that this buffer is now fully painted with this frame's
             * character, so the next dirty clear on it is safe. */
            s_bbox_x0[s_render_idx] = 0;  s_bbox_y0[s_render_idx] = 0;
            s_bbox_x1[s_render_idx] = s_rw - 1; s_bbox_y1[s_render_idx] = s_rh - 1;
        } else {
            int cx0 = s_char_x0, cy0 = s_char_y0;
            int cx1 = s_char_x1, cy1 = s_char_y1;
            int px0 = s_bbox_x0[s_render_idx], py0 = s_bbox_y0[s_render_idx];
            int px1 = s_bbox_x1[s_render_idx], py1 = s_bbox_y1[s_render_idx];

            if (px0 < 0 || py0 < 0 || px1 < px0 || py1 < py0) {
                /* this buffer's contents are unknown: paint it entirely */
                s_clr_x0 = 0; s_clr_y0 = 0;
                s_clr_x1 = s_rw - 1; s_clr_y1 = s_rh - 1;
            } else {
                /* union of the new pose and the pose this buffer still holds */
                s_clr_x0 = (px0 < cx0) ? px0 : cx0;
                s_clr_y0 = (py0 < cy0) ? py0 : cy0;
                s_clr_x1 = (px1 > cx1) ? px1 : cx1;
                s_clr_y1 = (py1 > cy1) ? py1 : cy1;
                s_clr_x0 -= L2D_CLEAR_MARGIN; s_clr_y0 -= L2D_CLEAR_MARGIN;
                s_clr_x1 += L2D_CLEAR_MARGIN; s_clr_y1 += L2D_CLEAR_MARGIN;
                if (s_clr_x0 < 0) s_clr_x0 = 0;
                if (s_clr_y0 < 0) s_clr_y0 = 0;
                if (s_clr_x1 > s_rw - 1) s_clr_x1 = s_rw - 1;
                if (s_clr_y1 > s_rh - 1) s_clr_y1 = s_rh - 1;
            }

            /* record what this buffer will hold once the workers finish */
            s_bbox_x0[s_render_idx] = (s_char_x0 < 0) ? 0 : s_char_x0;
            s_bbox_y0[s_render_idx] = (s_char_y0 < 0) ? 0 : s_char_y0;
            s_bbox_x1[s_render_idx] = s_char_x1;
            s_bbox_y1[s_render_idx] = s_char_y1;
        }

        /* split the two bands so each core rasterises roughly the same amount
         * of triangle work. The head/hair has far more small triangles than the
         * body, so a fixed 50/50 (or bbox-midpoint) split leaves one core idle. */
        int cy_mid = hiyori_work_split();
        cy_mid = hiyori_split_adjust(cy_mid);
        s_worker_y0[0] = 0;           s_worker_y1[0] = cy_mid;
        s_worker_y0[1] = cy_mid + 1;  s_worker_y1[1] = s_rh - 1;

        /* run the two band workers in parallel and wait for both to finish */
        const int64_t td0 = esp_timer_get_time();
        s_band_dispatch_us = td0;
        xTaskNotifyGive(s_worker_task[0]);
        xTaskNotifyGive(s_worker_task[1]);
        xSemaphoreTake(s_done_sem, portMAX_DELAY);
        xSemaphoreTake(s_done_sem, portMAX_DELAY);
        L2D_PROF_END(s_t_draw, td0);

        /* reduced-resolution modes: upscale the scratch buffer into the full
         * display buffer and flush it before publishing */
        if (s_rscale > 1) {
            /* M2C rejects FLAG_UNALIGNED outright (esp_cache_msync.c:134), so the
             * range must be rounded up to whole cache lines instead. */
            esp_cache_msync(s_rb, ((size_t)s_rw * s_rh * 2 + 127u) & ~(size_t)127u,
                            ESP_CACHE_MSYNC_FLAG_DIR_M2C);
            hiyori_upscale(s_disp_buf[s_render_idx], s_rb);
            esp_cache_msync(s_disp_buf[s_render_idx],
                            (size_t)L2D_DISP_W * L2D_DISP_H * 2,
                            ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        }

        /* publish (workers already flushed their bands) and push to the panel.
         * The buffer that was on screen becomes "held": LVGL may still be
         * flushing it, so it stays reserved until the consumer acks. These two
         * assignments are the entire handoff - no wait, no copy. */
        s_held_idx = s_disp_idx;
        s_disp_idx = s_render_idx;
        L2D_PROF_T0(tc0);
        if (s_frame_cb != NULL) {
            s_frame_pending = 1;
            s_frame_cb();
        }
        L2D_PROF_END(s_t_cb, tc0);
        s_render_idx = (s_render_idx + 1) % 3;

        s_frames++;
        /* The diagnostic below is emitted with ESP_LOGD, which the default log
         * level (INFO) compiles out. The scan itself, however, is NOT compiled
         * out: it walks all s_rw*s_rh pixels in PSRAM and accumulates a CRC
         * every 30 frames. Gate the whole block (and the counters it reads) on
         * the compile-time log level so it costs nothing in a release build.
         * To see it, raise CONFIG_LOG_MAXIMUM_LEVEL to 4 (Debug) in menuconfig. */
#if L2D_PROF
        if ((s_frames % 30) == 0) {
            uint32_t n = (uint32_t)s_frames;
            uint32_t draw_us = (uint32_t)(s_t_draw / n);
            uint32_t render_fps = draw_us > 0 ? (1000000u / draw_us) : 0;
            ESP_LOGI(TAG, "frame=%d res=%dx%d draw_fps=%lu psram_free=%u",
                     s_frames, s_rw, s_rh, (unsigned long)render_fps,
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
            ESP_LOGI(TAG, "prof(us/frame): deform=%llu draw=%llu clear=%llu mask=%llu tris=%llu touch=%llu cb=%llu span_mask=%lu span_draw=%lu",
                     (unsigned long long)(s_t_deform / n),
                     (unsigned long long)(s_t_draw / n),
                     (unsigned long long)(s_t_clear / n),
                     (unsigned long long)(s_t_mask / n),
                     (unsigned long long)(s_t_tris / n),
                     (unsigned long long)(s_t_touch / n),
                     (unsigned long long)(s_t_cb / n),
                     (unsigned long)(s_bbox_mask / n),
                     (unsigned long)(s_bbox_draw / n));
        }
#endif

        /* Yield one tick instead of two: the workers already pace the loop to
         * the real rasterisation cost, so a fixed 2 ms sleep only capped the
         * achievable frame rate (30 fps -> ~33 fps ceiling). */
        vTaskDelay(s_frame_pending ? pdMS_TO_TICKS(L2D_PACE_BUSY_MS) : 1);
    }
}

void l2d_set_touch_point(int pressed, int x, int y)
{
    portENTER_CRITICAL(&s_touch_input_mux);
    s_touch_input_down = pressed != 0;
    s_touch_input_x = x;
    s_touch_input_y = y;
    portEXIT_CRITICAL(&s_touch_input_mux);
}

const void *l2d_get_frame_buffer(void)
{
    return s_disp_buf[s_disp_idx];
}

void l2d_frame_consumed(void)
{
    /* Anchor the recycle deadline to the moment LVGL actually released the
     * buffer, so the fallback wait in hiyori_task() is measured per published
     * frame instead of restarting from scratch every iteration. */
    s_disp_done_us = esp_timer_get_time();
    s_frame_pending = 0;
    s_held_idx = -1;   /* LVGL finished with it: the buffer is free to reuse */

    /* Handoff rate: one tick per frame that LVGL actually flushed end-to-end,
     * so it drops whenever the display pipeline (not the rasteriser) is the
     * bottleneck. */
    if (s_fps_t0 == 0) s_fps_t0 = s_disp_done_us;
    s_fps_n++;
    const int64_t dt = s_disp_done_us - s_fps_t0;
    if (dt >= 2000000) {
        ESP_LOGI(TAG, "fps: %.2f", (double)s_fps_n * 1e6 / (double)dt);
        s_fps_t0 = s_disp_done_us;
        s_fps_n = 0;
    }
}

void l2d_frame_dropped(void)
{
    /* The consumer refused this frame (LVGL busy, view hidden, ...), so it was
     * never blitted and its buffer is reusable immediately - that is exactly
     * what not acking it buys us. s_disp_done_us is deliberately left alone so
     * the fallback wait in hiyori_task() keeps measuring from the last real
     * handoff. */
    s_frame_pending = 0;
    s_held_idx = -1;
}

void l2d_set_frame_cb(void (*cb)(void))
{
    s_frame_cb = cb;
}

int l2d_get_background(void)
{
    return s_bg_idx;
}

void l2d_set_background_file(const char *path)
{
    snprintf(s_sw_bg, sizeof(s_sw_bg), "%s", path != NULL ? path : "");
    s_bg_sd_pending = 1;

    /* Remember the SD file; an empty path selects the solid fallback. */
    l2d_port_settings_set_str("bg_file", path != NULL ? path : "");
}

int l2d_get_resolution(void)
{
    return s_res_mode;
}

/* Reallocate the clip-mask coverage buffers at the current half render
 * resolution. Runs in the render task context (never races with the workers). */
static void hiyori_resize_masks(void)
{
    for (int k = 0; k < s_K; k++) {
        if (s_mask_buf[k] != NULL) heap_caps_free(s_mask_buf[k]);
        s_mask_buf[k] = (uint8_t *)l2d_alloc((size_t)s_mw * s_mh);
        /* allocation failure degrades to unclipped rendering (safe) */
    }
}

/* Apply a queued resolution change. Runs in the render task context. */
static void hiyori_apply_resolution(void)
{
    switch (s_res_mode) {
        case L2D_RES_LOW:    s_rw = RB_W / 4; s_rh = RB_H / 4; break;  /* 120x200 */
        case L2D_RES_MEDIUM: s_rw = RB_W / 2; s_rh = RB_H / 2; break;  /* 240x400 */
        default:                s_rw = RB_W;     s_rh = RB_H;     break;  /* 480x800 */
    }
    s_rscale = RB_W / s_rw;   /* 1, 2 or 4 */
    s_prj_x = (float)s_rw / (float)RB_W;
    s_prj_y = (float)s_rh / (float)RB_H;
    s_mw = s_rw >> 1;
    s_mh = s_rh >> 1;

    /* worker bands are expressed in render coordinates */
    s_worker_y0[0] = 0;           s_worker_y1[0] = s_rh / 2 - 1;
    s_worker_y0[1] = s_rh / 2;    s_worker_y1[1] = s_rh - 1;

    hiyori_resize_masks();

    /* repaint both display buffers from scratch at the new resolution */
    s_full_repaint = 2;
}

/* Nearest-neighbour upscale of the s_rw x s_rh render buffer (stride s_rw) into
 * the full 480x800 display buffer (stride RB_W). Only used when s_rscale > 1. */
static void hiyori_upscale(uint16_t *dst, const uint16_t *src)
{
    if (s_ppa_srm != NULL) {
        ppa_srm_oper_config_t cfg = {
            .in  = {
                .buffer       = src,
                .pic_w        = (uint32_t)s_rw,
                .pic_h        = (uint32_t)s_rh,
                .block_w      = (uint32_t)s_rw,
                .block_h      = (uint32_t)s_rh,
                .block_offset_x = 0,
                .block_offset_y = 0,
                .srm_cm       = PPA_SRM_COLOR_MODE_RGB565,
            },
            .out = {
                .buffer       = dst,
                .buffer_size  = (uint32_t)L2D_DISP_W * L2D_DISP_H * 2,
                .pic_w        = (uint32_t)RB_W,
                .pic_h        = (uint32_t)RB_H,
                .block_offset_x = 0,
                .block_offset_y = 0,
                .srm_cm       = PPA_SRM_COLOR_MODE_RGB565,
            },
            .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
            .scale_x        = (float)s_rscale,
            .scale_y        = (float)s_rscale,
            .mirror_x       = false,
            .mirror_y       = false,
            .rgb_swap       = false,
            .byte_swap      = false,
            .alpha_update_mode = PPA_ALPHA_NO_CHANGE,
            .alpha_fix_val  = 0,
            .mode           = PPA_TRANS_MODE_BLOCKING,
            .user_data      = NULL,
        };
        if (ppa_do_scale_rotate_mirror(s_ppa_srm, &cfg) == ESP_OK) return;
        /* fall through to the software path on any PPA failure */
    }

    for (int y = 0; y < s_rh; y++) {
        const uint16_t *srow = &src[y * s_rw];
        for (int sy = 0; sy < s_rscale; sy++) {
            uint16_t *drow = &dst[(y * s_rscale + sy) * RB_W];
            for (int x = 0; x < s_rw; x++) {
                uint32_t cc = (uint32_t)srow[x];
                cc |= cc << 16;   /* two identical 16-bit pixels */
                for (int sx = 0; sx < s_rscale; sx += 2) {
                    *(uint32_t *)&drow[x * s_rscale + sx] = cc;
                }
            }
        }
    }
}

/* Apply a queued SD-card background switch. Runs in the render task context. */
static void hiyori_apply_bg_switch(void)
{
    if (s_sw_bg[0] == '\0') {
        /* No SD selection: use the solid fallback, not an embedded scene. */
        s_bg_sd_active = 0;
        s_bg_none = 1;
        s_full_repaint = 2;
        return;
    }

    s_bg_sd_active = 0;
    s_bg_none = 1;
    s_full_repaint = 2;

    /* 整帧背景是一大块读，同样登记成 SD 读者。 */
    if (!l2d_port_sd_acquire()) {
        ESP_LOGW(TAG, "bg: SD busy (USB host), skip %s", s_sw_bg);
        return;
    }
    FILE *f = fopen(s_sw_bg, "rb");
    if (f == NULL) {
        ESP_LOGW(TAG, "bg: cannot open %s", s_sw_bg);
        l2d_port_sd_release();
        return;
    }
    if (s_bg_sd == NULL) {
        s_bg_sd = (uint16_t *)l2d_alloc((size_t)RB_W * RB_H * 2);
        if (s_bg_sd == NULL) {
            ESP_LOGE(TAG, "bg: no PSRAM for SD background");
            fclose(f);
            l2d_port_sd_release();
            return;
        }
    }
    size_t got = fread(s_bg_sd, 1, (size_t)RB_W * RB_H * 2, f);
    fclose(f);
    l2d_port_sd_release();
    if (got != (size_t)RB_W * RB_H * 2) {
        ESP_LOGW(TAG, "bg: short read (%u/%u bytes) from %s",
                 (unsigned)got, (unsigned)(RB_W * RB_H * 2), s_sw_bg);
        return;
    }
    s_bg_sd_active = 1;
    s_bg_none = 0;
    s_full_repaint = 2;
    ESP_LOGI(TAG, "bg: loaded %s", s_sw_bg);
}

/* Apply a queued model switch. Runs in the render task context. */
static void hiyori_apply_switch(void)
{
    int ok = 0;

    if (s_sw_l2d[0] == '\0') {
        /* back to the model baked into flash (skipped when there is none) */
        ok = (hiyori_load() == 0);
#if L2D_HAVE_EMBEDDED_MODEL
        if (ok) snprintf(s_model_name, sizeof(s_model_name), "haru");
#endif
    } else if (!l2d_port_sd_acquire()) {
        /* 卡正在 USB 主机手上：本次切换整体放弃（下面的失败分支会回退到内置
         * 模型），而不是让 7 次 l2d_read_file 各自去抢名额、读到一半失败。 */
        ESP_LOGW(TAG, "model switch skipped: SD is with the USB host");
    } else {
        size_t l2d_len = 0, rgb_len = 0, alpha_len = 0;
        size_t rgb1_len = 0, alpha1_len = 0, rgb2_len = 0, alpha2_len = 0;
        uint8_t *b_l2d = l2d_read_file(s_sw_l2d, &l2d_len);
        uint8_t *b_rgb = l2d_read_file(s_sw_rgb, &rgb_len);
        uint8_t *b_alpha = l2d_read_file(s_sw_alpha, &alpha_len);
        uint8_t *b_rgb1 = NULL, *b_alpha1 = NULL, *b_rgb2 = NULL, *b_alpha2 = NULL;
        int has_tex1 = 0, has_tex2 = 0;
        /* The atlas size is derived from the page-0 file length, not compiled
         * in, so 256/512/1024 exports all load. Page 1/2 must match page 0. */
        int sz = 0;
        if (rgb_len >= 2 && rgb_len % 2 == 0) {
            int s = (int)(sqrtf((float)rgb_len * 0.5f) + 0.5f);
            if ((s == 256 || s == 512 || s == 1024) &&
                (size_t)s * s * 2 == rgb_len) sz = s;
        }
        const size_t tex_rgb_sz = (size_t)sz * sz * 2;
        const size_t tex_a_sz   = (size_t)sz * sz;
        if (sz == 0 || alpha_len != tex_a_sz) {
            ESP_LOGE(TAG, "texture size mismatch: rgb=%u alpha=%u",
                     (unsigned)rgb_len, (unsigned)alpha_len);
            b_l2d = NULL; /* force the failure path below */
        }
        if (s_sw_rgb1[0] != '\0') {
            b_rgb1 = l2d_read_file(s_sw_rgb1, &rgb1_len);
            b_alpha1 = l2d_read_file(s_sw_alpha1, &alpha1_len);
            has_tex1 = (b_rgb1 != NULL && b_alpha1 != NULL &&
                        rgb1_len == tex_rgb_sz && alpha1_len == tex_a_sz);
        }
        if (s_sw_rgb2[0] != '\0') {
            b_rgb2 = l2d_read_file(s_sw_rgb2, &rgb2_len);
            b_alpha2 = l2d_read_file(s_sw_alpha2, &alpha2_len);
            has_tex2 = (b_rgb2 != NULL && b_alpha2 != NULL &&
                        rgb2_len == tex_rgb_sz && alpha2_len == tex_a_sz);
        }
        if (b_l2d != NULL && b_rgb != NULL && b_alpha != NULL &&
            sz != 0 && rgb_len == tex_rgb_sz && alpha_len == tex_a_sz) {
            ESP_LOGI(TAG, "loading model assets: l2d=%u rgb=%u alpha=%u sz=%d t1=%d t2=%d",
                     (unsigned)l2d_len, (unsigned)rgb_len, (unsigned)alpha_len,
                     sz, has_tex1, has_tex2);
            int lrc = hiyori_load_from(b_l2d, l2d_len, b_rgb, b_alpha, rgb_len,
                                       b_rgb1, b_alpha1, b_rgb2, b_alpha2,
                                       has_tex1, has_tex2);
            ok = (lrc == 0);
            if (!ok) s_last_load_rc = lrc;
            if (ok) {
                const char *base = strrchr(s_sw_l2d, '/');
                base = (base != NULL) ? base + 1 : s_sw_l2d;
                snprintf(s_model_name, sizeof(s_model_name), "%.*s", 47, base);

                /* load the model's baked idle motion if present; when missing
                 * the renderer falls back to the generic procedural idle */
                if (s_sw_motion[0] != '\0') {
                    size_t mlen = 0;
                    uint8_t *b_motion = l2d_read_file(s_sw_motion, &mlen);
                    if (b_motion != NULL) {
                        hiyori_motion_load(b_motion, mlen);
                        free(b_motion);
                    } else {
                        ESP_LOGW(TAG, "motion: cannot read %s", s_sw_motion);
                        /* keep the motion layer consistent with the new model:
                         * hiyori_load_from() already freed the old motions, but
                         * a stale s_motion_active / s_motion_start would then be
                         * evaluated against the freshly zeroed clock. */
                        hiyori_motion_unload();
                    }
                } else {
                    hiyori_motion_unload();
                }
            }
        }
        free(b_l2d); free(b_rgb); free(b_alpha); free(b_rgb1); free(b_alpha1); free(b_rgb2); free(b_alpha2);
        l2d_port_sd_release();
    }

    if (ok) {
        ESP_LOGI(TAG, "model switched to: %s (%d params, %d drawables, %d verts, %d tex)",
                 s_model_name, s_P, s_D, s_totalVerts, s_tex_count);
        /* reset animation/touch state and force a full repaint of both buffers */
        s_time = 0.0f;
        s_blink_start = -1.0f;
        s_t_ax = 0.0f; s_t_ay = 0.0f;
        s_touch_down = 0;
        /* The motion clock is measured in s_time, so the motion state has to be
         * reset with it: hiyori_motion_load() already cleared everything when a
         * motion blob came with the new model, but a switch to a model without
         * one (or back to the embedded model) leaves the previous s_motion_start
         * behind, and a stale s_motion_active would then be evaluated against a
         * clock that just jumped backwards. */
        s_motion_active = -1;
        s_motion_start = 0.0f;
        s_motion_timer = l2d_rand(8.0f, 16.0f);
        s_eval_only = NULL;
        s_eval_skip_params = 0;
        s_full_repaint = 2;
        s_last_bg_idx = -1;
    } else {
        ESP_LOGE(TAG, "model switch failed (rc=%d), falling back to embedded", s_last_load_rc);
        if (hiyori_load() != 0) {
            /* Nothing is available: either there are no embedded assets in this
             * build or they failed too. Keep the null-model guard armed so the
             * render task skips the geometry instead of reading freed
             * buffers. */
            ESP_LOGW(TAG, "no model loaded (embedded assets: %s)",
                     L2D_HAVE_EMBEDDED_MODEL ? "present" : "not built in");
            s_no_model = 1;
            s_model_name[0] = '\0';
            s_full_repaint = 2;
            return;
        }
#if L2D_HAVE_EMBEDDED_MODEL
        snprintf(s_model_name, sizeof(s_model_name), "haru");
#endif
        s_full_repaint = 2;
    }

    /* a model (SD or embedded) is now loaded — leave the "null" boot state */
    s_no_model = 0;
}

void l2d_switch_to(const char *l2d_path, const char *rgb_path, const char *alpha_path,
                      const char *rgb1_path, const char *alpha1_path,
                      const char *rgb2_path, const char *alpha2_path,
                      const char *motion_path)
{
    snprintf(s_sw_l2d, sizeof(s_sw_l2d), "%s", l2d_path != NULL ? l2d_path : "");
    snprintf(s_sw_rgb, sizeof(s_sw_rgb), "%s", rgb_path != NULL ? rgb_path : "");
    snprintf(s_sw_alpha, sizeof(s_sw_alpha), "%s", alpha_path != NULL ? alpha_path : "");
    snprintf(s_sw_rgb1, sizeof(s_sw_rgb1), "%s", rgb1_path != NULL ? rgb1_path : "");
    snprintf(s_sw_alpha1, sizeof(s_sw_alpha1), "%s", alpha1_path != NULL ? alpha1_path : "");
    snprintf(s_sw_rgb2, sizeof(s_sw_rgb2), "%s", rgb2_path != NULL ? rgb2_path : "");
    snprintf(s_sw_alpha2, sizeof(s_sw_alpha2), "%s", alpha2_path != NULL ? alpha2_path : "");
    snprintf(s_sw_motion, sizeof(s_sw_motion), "%s", motion_path != NULL ? motion_path : "");
    s_switch_pending = 1;
}

const char *l2d_model_name(void)
{
    return s_model_name;
}

static BaseType_t hiyori_create_task(TaskFunction_t task, const char *name,
                                     uint32_t stack_size, void *arg,
                                     TaskHandle_t *handle, BaseType_t core,
                                     UBaseType_t prio)
{
    BaseType_t result = xTaskCreatePinnedToCoreWithCaps(
                            task, name, stack_size, arg, prio, handle, core,
                            MALLOC_CAP_SPIRAM
                        );
    if (result == pdPASS) return result;

    ESP_LOGW(TAG, "Could not allocate %s task stack in PSRAM; trying internal RAM", name);
    return xTaskCreatePinnedToCoreWithCaps(
               task, name, stack_size, arg, prio, handle, core,
               MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT
           );
}

static void hiyori_free_startup_buffers(void)
{
    for (int i = 0; i < 3; i++) {
        heap_caps_free(s_disp_buf[i]);
        s_disp_buf[i] = NULL;
    }
    heap_caps_free(s_rb);
    s_rb = NULL;
    s_fb = NULL;
    s_bg = NULL;
    s_frame_pending = 0;
    s_held_idx = -1;
}

esp_err_t l2d_create(void)
{
    if (s_task != NULL || s_fb != NULL || s_disp_buf[0] != NULL ||
            s_disp_buf[1] != NULL || s_disp_buf[2] != NULL || s_rb != NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    /* Let the platform layer bring up whatever it owns (NVS, SD card, ...)
     * before any hook below reads a setting or a model file. A failure is not
     * fatal: the renderer still draws the background. */
    esp_err_t ierr = l2d_port_init();
    if (ierr != ESP_OK) {
        ESP_LOGW(TAG, "l2d_port_init() failed (%s); continuing without storage",
                 esp_err_to_name(ierr));
    }

    srand((unsigned)esp_timer_get_time());  /* seed random pose generator */
    /* allocate three full-resolution 480x800 RGB565 buffers: one on screen, one
     * possibly still being flushed by LVGL, and one we rasterise into. 768 KiB
     * each (~2.3 MiB) which the ~14 MiB of free PSRAM absorbs easily. */
    for (int i = 0; i < 3; i++) {
        s_disp_buf[i] = (uint16_t *)l2d_alloc((size_t)L2D_DISP_W * L2D_DISP_H * 2);
    }
    /* scratch buffer used for the reduced-resolution modes (s_rw x s_rh, then
     * nearest-neighbour upscaled into the display buffer). */
    s_rb = (uint16_t *)l2d_alloc((size_t)RB_W * RB_H * 2);
    if (!s_disp_buf[0] || !s_disp_buf[1] || !s_disp_buf[2] || !s_rb) {
        ESP_LOGE(TAG, "failed to allocate render buffers");
        hiyori_free_startup_buffers();
        return ESP_ERR_NO_MEM;
    }
    /* register a dedicated PPA SRM client once; the software fallback in
     * hiyori_upscale() covers a registration failure. */
    if (s_ppa_srm == NULL) {
        ppa_client_config_t pcfg = {
            .oper_type             = PPA_OPERATION_SRM,
            .max_pending_trans_num = 1,
            .data_burst_length     = PPA_DATA_BURST_LENGTH_128,
        };
        esp_err_t perr = ppa_register_client(&pcfg, &s_ppa_srm);
        if (perr != ESP_OK) {
            s_ppa_srm = NULL;
            ESP_LOGW(TAG, "PPA SRM client unavailable (%s); upscale stays in software",
                     esp_err_to_name(perr));
        }
    }

    s_fb = s_disp_buf[0];
    s_render_idx = 0;
    s_disp_idx = 0;
    s_held_idx = -1;
    s_frame_pending = 0;
    s_disp_done_us = esp_timer_get_time();
    for (int i = 0; i < 3; i++) {
        s_bbox_x0[i] = s_bbox_y0[i] = -1;
        s_bbox_x1[i] = s_bbox_y1[i] = -1;
    }

    /* Start on the solid no-selection background; SD-card images are restored
     * by l2d_create()'s tail from NVS. */
    s_bg = NULL;
    for (int b = 0; b < 3; b++) {
        for (size_t i = 0; i < (size_t)L2D_DISP_W * L2D_DISP_H; i++) {
            s_disp_buf[b][i] = 0x1082;
        }
        esp_cache_msync(s_disp_buf[b], (size_t)RB_W * RB_H * 2,
                        ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    }

    /* Boot with NO model loaded: the renderer draws only the background
     * ("null" screen) so the embedded hiyori model never flashes before the
     * saved / first SD-card model is restored (ui_model.c). */
    s_no_model = 1;
    s_model_name[0] = '\0';
    ESP_LOGI(TAG, "started in null state (background only); waiting for the saved model");

    hiyori_render();
    esp_cache_msync(s_disp_buf[0], (size_t)L2D_DISP_W * L2D_DISP_H * 2,
                    ESP_CACHE_MSYNC_FLAG_DIR_C2M);

    /* create the two band workers (one per core) and their completion gate */
    s_done_sem = xSemaphoreCreateCounting(2, 0);
    if (s_done_sem == NULL) {
        ESP_LOGE(TAG, "failed to allocate render worker semaphore");
        hiyori_free_startup_buffers();
        return ESP_ERR_NO_MEM;
    }
    s_worker_y0[0] = 0;           s_worker_y1[0] = s_rh / 2 - 1;
    s_worker_y0[1] = s_rh / 2;    s_worker_y1[1] = s_rh - 1;
    BaseType_t worker0_result = hiyori_create_task(
                                    hiyori_worker, "hiyori_w0", 4096,
                                    (void *)(uintptr_t)0, &s_worker_task[0], 0, 5
                                );
    if (worker0_result != pdPASS) {
        ESP_LOGE(TAG, "failed to create render worker 0");
        vSemaphoreDelete(s_done_sem);
        s_done_sem = NULL;
        hiyori_free_startup_buffers();
        return ESP_ERR_NO_MEM;
    }
    BaseType_t worker1_result = hiyori_create_task(
                                    hiyori_worker, "hiyori_w1", 4096,
                                    (void *)(uintptr_t)1, &s_worker_task[1], 1, 5
                                );
    if (worker1_result != pdPASS) {
        ESP_LOGE(TAG, "failed to create render worker 1");
        vTaskDeleteWithCaps(s_worker_task[0]);
        s_worker_task[0] = NULL;
        vSemaphoreDelete(s_done_sem);
        s_done_sem = NULL;
        hiyori_free_startup_buffers();
        return ESP_ERR_NO_MEM;
    }

    /* Pin the render loop to CPU 1 so CPU 0 (IDLE0) stays free for the
     * task watchdog / esp_timer task. The coordinator runs above its own w1
     * worker (both live on CPU 1) so the semaphore hand-off preempts w1
     * immediately instead of waiting for the next tick. */
    BaseType_t ok = hiyori_create_task(hiyori_task, "hiyori", 8192,
                                       NULL, &s_task, 1, 6);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "failed to create render task");
        vTaskDeleteWithCaps(s_worker_task[0]);
        vTaskDeleteWithCaps(s_worker_task[1]);
        s_worker_task[0] = NULL;
        s_worker_task[1] = NULL;
        s_task = NULL;
        vSemaphoreDelete(s_done_sem);
        s_done_sem = NULL;
        hiyori_free_startup_buffers();
        return ESP_ERR_NO_MEM;
    }

    /* Apply the saved resolution + background from NVS.
     *
     * The stored mode is applied directly rather than through a setter, so a
     * boot never writes the compiled-in default back into NVS and freezes it
     * on a fresh device. */
    {
        /* Full resolution costs ~16 ms more in the triangle rasteriser than the
         * 240x400 render plus a PPA upscale (~30.4 fps vs ~25.5 fps measured).
         *
         * Cap at MEDIUM rather than merely defaulting to it: the setting is
         * persisted, so a device that was ever switched to HIGH would boot
         * straight back into ~19 fps and never recover. LOW is still honoured
         * for anyone who explicitly wants the extra headroom. */
        int mode = (int)l2d_port_settings_get_i32("res_mode", L2D_RES_MEDIUM);
        if (mode < L2D_RES_HIGH) mode = L2D_RES_HIGH;
        if (mode > L2D_RES_LOW) mode = L2D_RES_LOW;
        if (mode < L2D_RES_MEDIUM) mode = L2D_RES_MEDIUM;  /* HIGH == 0 */
        s_res_mode = mode;
        s_res_pending = 1;
    }

    char bgfile[160];
    if (l2d_port_settings_get_str("bg_file", bgfile, sizeof(bgfile), "") && bgfile[0]) {
        l2d_set_background_file(bgfile);
    } else {
        s_bg_sd_active = 0;
        s_bg_none = 1;
    }

    return ESP_OK;
}

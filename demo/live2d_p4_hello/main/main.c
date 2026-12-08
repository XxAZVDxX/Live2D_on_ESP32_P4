/* ---------------------------------------------------------------------------
 * live2d_p4_hello — show a Live2D model on an ESP32-P4 MIPI-DSI panel.
 *
 * This file is deliberately the only piece of "board glue" you need. It does
 * exactly four things:
 *
 *   1. bring up the panel (ST7102 over MIPI-DSI) + the LVGL port
 *   2. create a full-screen lv_image and point it at the renderer's framebuffer
 *   3. tell the renderer which model to load (from the SD card)
 *   4. hand every rendered frame to LVGL and acknowledge it once LVGL has
 *      actually read it
 *
 * The heavy lifting (parsing .l2d, triangle rasterising, physics, masks,
 * blinking) lives in the live2d_p4 component, pulled in through
 * idf_component.yml - this project only holds board glue. Everything the
 * component needs from the rest of the application (settings, SD storage)
 * comes from its default port layer plus the three overrides in sd_card.c.
 *
 * STEP 4 IS THE PART PEOPLE GET WRONG. See the comment on
 * display_refr_ready_cb() and README.md §"How frames reach the screen".
 * ------------------------------------------------------------------------- */

#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_cache.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_ldo_regulator.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "driver/i2c_master.h"

#include "esp_lcd_st7102.h"
#include "esp_lcd_touch_st7123.h"   /* optional touch */
#include "st7102_init_cmds.h"

#include "live2d_p4.h"
#include "screen_backlight.h"
#include "sd_card.h"

static const char *TAG = "demo";

/* ---- panel / board constants -------------------------------------------- */
#define LCD_H_RES 480
#define LCD_V_RES 800

#if LV_COLOR_DEPTH == 16
#define MIPI_DPI_PX_FORMAT    (LCD_COLOR_FMT_RGB565)
#define DEMO_LV_COLOR_FORMAT  (LV_COLOR_FORMAT_RGB565)
#define DEMO_BPP              16
#else
#error "This demo assumes LV_COLOR_DEPTH == 16 (RGB565)."
#endif

/* MIPI-DSI PHY power comes from an internal LDO on the P4. */
#define DSI_PHY_LDO_CHAN        3
#define DSI_PHY_LDO_VOLTAGE_MV  2500

/* Touch controller (ST7123) shares I2C0 with the audio codec on this board. */
#define TOUCH_I2C_NUM      0
#define TOUCH_I2C_CLK_HZ   400000
#define TOUCH_I2C_TIMEOUT  100
#define TOUCH_I2C_SCL      ((gpio_num_t)8)
#define TOUCH_I2C_SDA      ((gpio_num_t)7)

/* ---- where the model lives on the SD card ------------------------------- */
/* Produced by tools/make_live2d_folder.command (see README §"Getting a model").
 * The filenames are free-form; only the ORDER of the arguments to
 * l2d_switch_to() matters. */
#define SD_MOUNT      "/sdcard"
#define MODEL_L2D     SD_MOUNT "/live2d/haru.l2d"
#define MODEL_TEX_RGB SD_MOUNT "/live2d/haru_tex.rgb565"
#define MODEL_TEX_A   SD_MOUNT "/live2d/haru_tex.alpha"
#define MODEL_TEX1_RGB SD_MOUNT "/live2d/haru_tex1.rgb565"
#define MODEL_TEX1_A  SD_MOUNT "/live2d/haru_tex1.alpha"
#define MODEL_TEX2_RGB SD_MOUNT "/live2d/haru_tex2.rgb565"
#define MODEL_TEX2_A  SD_MOUNT "/live2d/haru_tex2.alpha"
#define MODEL_MOTION  SD_MOUNT "/live2d/haru.motion"

/* ---- state -------------------------------------------------------------- */
static esp_lcd_panel_handle_t     s_panel;
static esp_lcd_panel_io_handle_t  s_panel_io;
static i2c_master_bus_handle_t    s_i2c_bus;
static esp_lcd_touch_handle_t     s_touch;
static lv_display_t              *s_disp;

static lv_obj_t         *s_img;        /* full-screen Live2D widget */
static lv_image_dsc_t    s_img_dsc;    /* points at the renderer's buffer */
static volatile bool     s_publish_pending;  /* frame handed to LVGL, not acked */
static uint32_t          s_frames_shown;

/* ===========================================================================
 * STEP 1 — panel + LVGL
 * ========================================================================= */

static void dsi_phy_power_on(void)
{
    esp_ldo_channel_handle_t ldo = NULL;
    const esp_ldo_channel_config_t cfg = {
        .chan_id    = DSI_PHY_LDO_CHAN,
        .voltage_mv = DSI_PHY_LDO_VOLTAGE_MV,
    };
    ESP_ERROR_CHECK(esp_ldo_acquire_channel(&cfg, &ldo));
    ESP_LOGI(TAG, "MIPI-DSI PHY powered (LDO%d @ %d mV)",
             DSI_PHY_LDO_CHAN, DSI_PHY_LDO_VOLTAGE_MV);
}

static void lcd_init(void)
{
    dsi_phy_power_on();
    /* The backlight driver must exist before the panel is switched on. */
    ESP_ERROR_CHECK(screen_backlight_init());

    /* ---- DSI bus ------------------------------------------------------- */
    esp_lcd_dsi_bus_handle_t dsi_bus = NULL;
    const esp_lcd_dsi_bus_config_t bus_cfg = {
        .bus_id             = 0,
        .num_data_lanes     = 2,
        .phy_clk_src        = MIPI_DSI_PHY_CLK_SRC_DEFAULT,
        .lane_bit_rate_mbps = 820,
    };
    ESP_ERROR_CHECK(esp_lcd_new_dsi_bus(&bus_cfg, &dsi_bus));

    /* ---- DBI command channel ------------------------------------------- */
    const esp_lcd_dbi_io_config_t dbi_cfg = ST7102_MIPI_PANEL_IO_DBI_CONFIG();
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_dbi(dsi_bus, &dbi_cfg, &s_panel_io));

    /* ---- DPI video path -------------------------------------------------
     * num_fbs = 2 gives us double buffering with avoid_tearing below. The
     * framebuffers are allocated by the DPI driver in PSRAM; LVGL will draw
     * straight into them (zero-copy), so no extra draw buffer is needed. */
    esp_lcd_dpi_panel_config_t dpi_cfg = ST7102_MIPI_480_800_PANEL_60HZ_DPI_CONFIG(MIPI_DPI_PX_FORMAT);
    dpi_cfg.num_fbs = 2;

    st7102_vendor_config_t vendor_cfg = {
        .init_cmds      = lcd_init_cmds,
        .init_cmds_size = lcd_init_cmds_size,
        .flags.use_mipi_interface = 1,
        .mipi_config = {
            .dsi_bus     = dsi_bus,
            .dpi_config  = &dpi_cfg,
        },
    };
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num  = -1,               /* no reset line on this board */
        .rgb_ele_order   = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel  = DEMO_BPP,
        .vendor_config   = &vendor_cfg,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7102(s_panel_io, &panel_cfg, &s_panel));

    ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));   /* ~720 ms of init commands */
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));
    ESP_ERROR_CHECK(screen_backlight_set(screen_backlight_get()));   /* 100% */

    /* 2D DMA blitter: composites LVGL's image blit into the panel framebuffer
     * in hardware instead of on the CPU. */
    ESP_ERROR_CHECK(esp_lcd_dpi_panel_enable_dma2d(s_panel));

    ESP_LOGI(TAG, "panel ready: %dx%d RGB565, 2 data lanes @ 820 Mbps",
             LCD_H_RES, LCD_V_RES);
}

static void lvgl_init(void)
{
    const lvgl_port_cfg_t port_cfg = {
        .task_priority      = 7,
        .task_stack         = 4096 * 4,
        .task_affinity      = -1,       /* either core */
        .task_max_sleep_ms  = 500,
        .timer_period_ms    = 5,
    };
    ESP_ERROR_CHECK(lvgl_port_init(&port_cfg));

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle      = s_panel_io,
        .panel_handle   = s_panel,
        /* buffer_size is ignored in direct_mode, but esp_lvgl_port still reads
         * it to sanity-check the panel geometry. */
        .buffer_size    = LCD_H_RES * LCD_V_RES,
        .double_buffer  = true,
        .hres           = LCD_H_RES,
        .vres           = LCD_V_RES,
        .monochrome     = false,
        .color_format   = DEMO_LV_COLOR_FORMAT,
        .rotation       = { .swap_xy = false, .mirror_x = false, .mirror_y = false },
        .rounder_cb     = NULL,
        .flags = {
            .buff_dma     = false,
            .buff_spiram  = true,
            /* direct_mode: LVGL renders straight into the DSI panel's own
             * framebuffers. This is the whole reason the demo is fast — the
             * Live2D frame is never copied. */
            .sw_rotate    = 0,
            .swap_bytes   = false,
            .full_refresh = false,
            .direct_mode  = true,
        },
    };
    const lvgl_port_display_dsi_cfg_t dsi_disp_cfg = {
        .flags = { .avoid_tearing = true },   /* requires double_buffer */
    };

    if (!lvgl_port_lock(2000)) {
        ESP_LOGE(TAG, "LVGL lock timeout during init");
        return;
    }
    s_disp = lvgl_port_add_disp_dsi(&disp_cfg, &dsi_disp_cfg);
    if (s_disp == NULL) {
        ESP_LOGE(TAG, "lvgl_port_add_disp_dsi failed");
        lvgl_port_unlock();
        return;
    }
    lvgl_port_unlock();

    /* Verify the zero-copy assumption. If this says STILL COPYING, the render
     * mode flags above did not take effect and you are paying a 768 KB memcpy
     * per frame. */
    void *fb0 = NULL, *fb1 = NULL;
    if (esp_lcd_dpi_panel_get_frame_buffer(s_panel, 2, &fb0, &fb1) == ESP_OK) {
        const void *active = lv_display_get_buf_active(s_disp) ? lv_display_get_buf_active(s_disp)->data : NULL;
        ESP_LOGI(TAG, "disp fb0=%p fb1=%p lvgl_active=%p -> %s",
                 fb0, fb1, active,
                 (active == fb0 || active == fb1) ? "ZERO-COPY OK" : "STILL COPYING");
    }
}

/* ---- optional touch ----------------------------------------------------- */

static void i2c_init(void)
{
    const i2c_master_bus_config_t cfg = {
        .clk_source        = I2C_CLK_SRC_DEFAULT,
        .i2c_port          = TOUCH_I2C_NUM,
        .scl_io_num        = TOUCH_I2C_SCL,
        .sda_io_num        = TOUCH_I2C_SDA,
        .flags.enable_internal_pullup = true,
    };
    ESP_ERROR_CHECK(i2c_new_master_bus(&cfg, &s_i2c_bus));
}

static void touch_init(void)
{
    esp_lcd_panel_io_handle_t tp_io = NULL;
    esp_lcd_panel_io_i2c_config_t tp_io_cfg = ESP_LCD_TOUCH_IO_I2C_ST7123_CONFIG();
    tp_io_cfg.scl_speed_hz          = TOUCH_I2C_CLK_HZ;
    /* The stock macro leaves this 0, which IDF interprets as "wait forever".
     * A missing touch controller would then hang the boot. */
    tp_io_cfg.transaction_timeout_ms = TOUCH_I2C_TIMEOUT;

    if (esp_lcd_new_panel_io_i2c(s_i2c_bus, &tp_io_cfg, &tp_io) != ESP_OK) {
        ESP_LOGW(TAG, "touch IO init failed - continuing without touch");
        return;
    }

    esp_lcd_touch_config_t tp_cfg = {
        .x_max        = LCD_H_RES,
        .y_max        = LCD_V_RES,
        .rst_gpio_num = GPIO_NUM_NC,
        .int_gpio_num = GPIO_NUM_NC,
        .levels       = { 0, 0 },
        .flags        = { 0, 0, 0 },
    };
    if (esp_lcd_touch_new_i2c_st7123(tp_io, &tp_cfg, &s_touch) != ESP_OK) {
        ESP_LOGW(TAG, "no touch controller found - running read-only");
        s_touch = NULL;
        return;
    }
    ESP_LOGI(TAG, "touch controller ready");
}

/* ===========================================================================
 * STEP 4 — publish frames to LVGL, ack them when LVGL is done
 *
 * THE CONTRACT, in one paragraph:
 *
 *   The renderer owns a small pool of 480x800 framebuffers. It hands you one
 *   and then refuses to reuse it until you call l2d_frame_consumed(). If you
 *   ack too early (right after lv_image_set_src()) the renderer overwrites
 *   pixels while LVGL is still blitting them — tearing and stray garbage
 *   frames. If you never ack, the renderer stalls at ~20 fps. The correct
 *   moment is LV_EVENT_REFR_READY, which LVGL fires after the refresh cycle
 *   that read the buffer has completed.
 *
 *   LV_EVENT_FLUSH_FINISH is NOT that moment: the DSI flush is asynchronous
 *   (DMA2D, completion in the trans-done ISR), so it fires before the copy out
 *   of LVGL's buffer is finished.
 *
 *   REFR_READY also fires for refresh cycles that drew nothing at all, hence
 *   the s_publish_pending gate — without it every unrelated repaint would
 *   release a buffer LVGL never touched.
 * ========================================================================= */

static void display_refr_ready_cb(lv_event_t *e)
{
    (void)e;
    if (!s_publish_pending) return;
    s_publish_pending = false;
    s_frames_shown++;
    l2d_frame_consumed();      /* "you may draw into that buffer again" */
}

/* Called by the renderer from its render task, once per finished frame. */
static void frame_ready_cb(void)
{
    const void *fb = l2d_get_frame_buffer();
    if (fb == NULL || s_img == NULL) return;

    /* Timeout 0: never block. esp_lvgl_port holds the LVGL mutex across the
     * whole lv_timer_handler() including the vsync wait, so blocking here can
     * cost 6+ ms. Skipping a frame is cheaper than waiting for the lock. */
    if (!lvgl_port_lock(0)) {
        /* The renderer is waiting for this frame's ack; without it every skip
         * burns a full timeout. Tell it we dropped the frame instead. */
        l2d_frame_dropped();
        return;
    }
    s_img_dsc.data = (const uint8_t *)fb;
    s_publish_pending = true;
    /* lv_image_set_src() invalidates the widget itself; no extra
     * lv_obj_invalidate() needed. */
    lv_image_set_src(s_img, &s_img_dsc);
    lvgl_port_unlock();
}

/* ---- LVGL image widget -------------------------------------------------- */

static void lvgl_image_create(void)
{
    if (!lvgl_port_lock(2000)) return;

    s_img_dsc.header.magic  = LV_IMAGE_HEADER_MAGIC;
    s_img_dsc.header.cf     = DEMO_LV_COLOR_FORMAT;
    s_img_dsc.header.w      = L2D_DISP_W;
    s_img_dsc.header.h      = L2D_DISP_H;
    s_img_dsc.header.stride = L2D_DISP_W * 2;
    s_img_dsc.data_size     = L2D_DISP_W * L2D_DISP_H * 2;
    s_img_dsc.data          = (const uint8_t *)l2d_get_frame_buffer();

    s_img = lv_image_create(lv_screen_active());
    lv_image_set_src(s_img, &s_img_dsc);
    lv_obj_set_pos(s_img, 0, 0);
    lv_obj_set_size(s_img, L2D_DISP_W, L2D_DISP_H);

    /* LVGL treats opa >= LV_OPA_MAX (253) as "fully opaque", and only that
     * range takes the fast path. LV_OPA_COVER is 255, which the PPA draw unit
     * rejects (its filter compares with <= instead of >=) — the 480x800 blit
     * then falls back to the CPU, i.e. ~19 ms per frame reading PSRAM. Using
     * LV_OPA_MAX looks identical but lets the hardware do it. */
    lv_obj_set_style_image_opa(s_img, LV_OPA_MAX, LV_PART_MAIN);

    lv_display_add_event_cb(s_disp, display_refr_ready_cb,
                            LV_EVENT_REFR_READY, NULL);

    /* A tiny corner label proves LVGL is alive independently of the renderer. */
    lv_obj_t *lbl = lv_label_create(lv_screen_active());
    lv_label_set_text(lbl, "Live2D on ESP32-P4");
    lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFFFF), 0);
    lv_obj_align(lbl, LV_ALIGN_TOP_MID, 0, 8);

    lvgl_port_unlock();
}

/* ---- touch → renderer --------------------------------------------------- */

static void touch_task(void *arg)
{
    (void)arg;
    while (true) {
        esp_lcd_touch_point_data_t pt = { 0 };
        uint8_t n = 0;
        esp_lcd_touch_read_data(s_touch);
        bool pressed = esp_lcd_touch_get_data(s_touch, &pt, &n, 1) && n > 0;

        /* Feed every sample, pressed or not: while pressed the renderer makes
         * the head and eyes follow the finger, and the release sample is what
         * makes the model let go and spring back. */
        l2d_set_touch_point(pressed ? 1 : 0, (int)pt.x, (int)pt.y);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/* ===========================================================================
 * STEP 3 — load a model
 * ========================================================================= */

static void load_model(void)
{
    /* l2d_switch_to() is asynchronous: it copies the paths and returns, and
     * the render task does the reading/parsing. Passing "" as the .l2d path
     * means "use the model baked into flash", which this demo does not ship, so
     * if the SD card is missing you get the background and a warning log
     * instead of a crash. */
    ESP_LOGI(TAG, "queuing model load from %s", MODEL_L2D);
    l2d_switch_to(MODEL_L2D,
                     MODEL_TEX_RGB, MODEL_TEX_A,
                     MODEL_TEX1_RGB, MODEL_TEX1_A,
                     MODEL_TEX2_RGB, MODEL_TEX2_A,
                     MODEL_MOTION);

    /* A model with fewer than 3 texture pages must pass NULL/"" for the pages
     * it does not have — see README. */
}

/* ===========================================================================
 * boot
 * ========================================================================= */

void app_main(void)
{
    ESP_LOGI(TAG, "live2d_p4_hello starting");

    /* l2d_create() calls the component's l2d_port_init(), which this demo
     * overrides in sd_card.c to mount the SD card. */
    i2c_init();
    lcd_init();
    touch_init();
    lvgl_init();

    /* Renderer: allocates 3x 768 KB framebuffers in PSRAM and starts its
     * render task. It boots with NO model ("null state") and just clears the
     * screen until l2d_switch_to() is applied. */
    ESP_ERROR_CHECK(l2d_create());

    /* Must be set before the first model load so the very first frame is
     * published. */
    l2d_set_frame_cb(frame_ready_cb);

    lvgl_image_create();
    load_model();

    if (s_touch != NULL) {
        xTaskCreate(touch_task, "touch", 3072, NULL, 4, NULL);
    }

    /* Report what actually made it to the screen. */
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        ESP_LOGI(TAG, "frames shown=%lu model=\"%s\" bg=%d res=%d heap=%u",
                 (unsigned long)s_frames_shown,
                 l2d_model_name(),
                 l2d_get_background(),
                 l2d_get_resolution(),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    }
}

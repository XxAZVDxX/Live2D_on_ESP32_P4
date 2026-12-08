/* ---------------------------------------------------------------------------
 * shims.c — everything live2d_manager.c needs from the rest of the world.
 *
 * It turned out to depend on only these symbols:
 *
 *   globals (1)
 *     const char *const hiyori_bg_names[5]       (from bg_data.h)
 *
 *   functions (10)
 *     settings_get_bool / set_bool
 *     settings_get_i32  / set_i32
 *     settings_get_str  / set_str
 *     storage_init / storage_is_mounted
 *     storage_sd_acquire / storage_sd_release
 *
 * Implement all of them and the renderer links. That's the entire porting
 * surface — the rest of this file is just doing it properly.
 * ------------------------------------------------------------------------- */

#include <stdio.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"

#include "shims.h"

/* The declarations for everything implemented below live in the sibling shim
 * headers, because the renderer includes those by their bare names.
 * Including them here too gives the compiler a prototype to check against, so a
 * signature drift is a build error instead of a silent link-time surprise. */
#include "settings.h"
#include "storage.h"
#include "bg_data.h"

static const char *TAG = "shims";

/* ===========================================================================
 * globals the renderer links against
 * ========================================================================= */

/* Four named slots plus an extra animated one inside the renderer; slots 0..4
 * paint a solid fallback colour. */
const char *const hiyori_bg_names[HIYORI_BG_COUNT] = {
    "Background 5", "Forest", "Night", "Ocean", "Sunset",
};

/* ===========================================================================
 * settings_* — NVS-backed key/value store
 *
 * The renderer persists animation preferences (speed, idle, auto-tap, blink,
 * breath) and the selected background/resolution. The real project has its own
 * store; plain NVS under one namespace reproduces the behaviour with a
 * twentieth of the code.
 * ========================================================================= */

#define SHIM_NVS_NS "l2ddemo"

static bool s_nvs_ready;

void settings_init(void)
{
    if (s_nvs_ready) return;

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* Partition was resized or written by another firmware: wipe and retry. */
        ESP_LOGW(TAG, "NVS needs a wipe (%s), erasing", esp_err_to_name(err));
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init failed: %s", esp_err_to_name(err));
        return;
    }
    s_nvs_ready = true;
}

bool settings_get_bool(const char *key, bool def)
{
    return settings_get_i32(key, def ? 1 : 0) != 0;
}

void settings_set_bool(const char *key, bool val)
{
    settings_set_i32(key, val ? 1 : 0);
}

int32_t settings_get_i32(const char *key, int32_t def)
{
    if (!s_nvs_ready) return def;

    nvs_handle_t h;
    if (nvs_open(SHIM_NVS_NS, NVS_READONLY, &h) != ESP_OK) return def;

    int32_t v = def;
    if (nvs_get_i32(h, key, &v) != ESP_OK) v = def;
    nvs_close(h);
    return v;
}

void settings_set_i32(const char *key, int32_t val)
{
    if (!s_nvs_ready) return;

    nvs_handle_t h;
    if (nvs_open(SHIM_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open(RW) failed for %s", key);
        return;
    }
    if (nvs_set_i32(h, key, val) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

bool settings_get_str(const char *key, char *out, size_t out_len, const char *def)
{
    if (out == NULL || out_len == 0) return false;

    /* Matching the real store: on a miss the default is written into `out` and
     * the return value is false (so callers can tell "stored" from "default"). */
    if (s_nvs_ready) {
        nvs_handle_t h;
        if (nvs_open(SHIM_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
            size_t len = out_len;
            esp_err_t err = nvs_get_str(h, key, out, &len);
            nvs_close(h);
            if (err == ESP_OK) return true;
        }
    }
    if (def != NULL) {
        snprintf(out, out_len, "%s", def);
    } else {
        out[0] = '\0';
    }
    return false;
}

void settings_set_str(const char *key, const char *val)
{
    if (!s_nvs_ready || val == NULL) return;

    nvs_handle_t h;
    if (nvs_open(SHIM_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open(RW) failed for %s", key);
        return;
    }
    if (nvs_set_str(h, key, val) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

/* ===========================================================================
 * storage_* — SD card, read-only, mounted once at boot
 *
 * Two details on this board are not obvious and cost hours if missed:
 *
 *   1. The SDMMC I/O pads are powered by an internal LDO (channel 4). Without
 *      enabling it the card never answers and sdmmc_card_init() times out.
 *   2. The card is on SDMMC Slot 0 (CLK=43, CMD=44, D0..D3=39..42). Slot 1 is
 *      wired to the on-board ESP32-C6 for ESP-Hosted.
 * ========================================================================= */

#define SD_MOUNT_POINT "/sdcard"
#define SD_PIN_CLK 43
#define SD_PIN_CMD 44
#define SD_PIN_D0  39
#define SD_PIN_D1  40
#define SD_PIN_D2  41
#define SD_PIN_D3  42

static volatile bool     s_sd_mounted;
static sdmmc_card_t     *s_sd_card;
static sd_pwr_ctrl_handle_t s_sd_pwr;

bool storage_init(void)
{
    if (s_sd_mounted) return true;

    /* ---- internal LDO for the SDMMC pads (LDO_VO4 on the P4) ------------ */
    if (s_sd_pwr == NULL) {
        const sd_pwr_ctrl_ldo_config_t ldo_cfg = { .ldo_chan_id = 4 };
        esp_err_t lerr = sd_pwr_ctrl_new_on_chip_ldo(&ldo_cfg, &s_sd_pwr);
        if (lerr != ESP_OK) {
            ESP_LOGW(TAG, "SD LDO init failed: %s", esp_err_to_name(lerr));
            s_sd_pwr = NULL;      /* carry on; some boards power it externally */
        }
    }

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;          /* NOT slot 1 (that is the C6) */
    if (s_sd_pwr != NULL) host.pwr_ctrl_handle = s_sd_pwr;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.clk   = (gpio_num_t)SD_PIN_CLK;
    slot.cmd   = (gpio_num_t)SD_PIN_CMD;
    slot.d0    = (gpio_num_t)SD_PIN_D0;
    slot.d1    = (gpio_num_t)SD_PIN_D1;
    slot.d2    = (gpio_num_t)SD_PIN_D2;
    slot.d3    = (gpio_num_t)SD_PIN_D3;
    slot.cd    = SDMMC_SLOT_NO_CD;
    slot.wp    = SDMMC_SLOT_NO_WP;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    const esp_vfs_fat_sdmmc_mount_config_t mount_cfg = {
        /* 4 handles is plenty (the model loader opens one file at a time) and
         * keeps the VFS FAT context small enough for internal RAM. */
        .format_if_mount_failed = false,
        .max_files = 4,
        .allocation_unit_size = 16 * 1024,
    };

    esp_err_t err = esp_vfs_fat_sdmmc_mount(SD_MOUNT_POINT, &host, &slot,
                                            &mount_cfg, &s_sd_card);
    if (err != ESP_OK) {
        /* Not fatal. The demo still boots; you just get the background. */
        ESP_LOGW(TAG, "SD mount failed: %s - model cannot be loaded",
                 esp_err_to_name(err));
        s_sd_card = NULL;
        return false;
    }

    s_sd_mounted = true;
    ESP_LOGI(TAG, "SD card mounted at %s (%.1f MB)",
             SD_MOUNT_POINT, (double)s_sd_card->csd.capacity / 2048.0);
    return true;
}

bool storage_is_mounted(void)
{
    return s_sd_mounted;
}

/* In the full application these coordinate with a USB-MSC handover task that
 * may unmount the volume at any moment. This demo never hands the card to a USB
 * host, so acquire() just reports availability and release() does nothing. */
bool storage_sd_acquire(void)
{
    return s_sd_mounted;
}

void storage_sd_release(void)
{
}

bool shims_sd_mounted(void)
{
    return s_sd_mounted;
}

/* ===========================================================================
 * demo entry points
 * ========================================================================= */

void shims_init(void)
{
    settings_init();
    storage_init();
}

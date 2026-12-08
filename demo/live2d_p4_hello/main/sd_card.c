/* ---------------------------------------------------------------------------
 * sd_card.c — SD card mount for the demo.
 *
 * The Live2D component does NOT own the SD card: it reads models through plain
 * fopen() and asks the application, via the optional hooks in
 * live2d_p4_port.h, whether the card is currently available. That is exactly
 * what this file does — it mounts the card once at boot and then answers the
 * two questions the renderer asks.
 *
 * Two details on this board are not obvious and cost hours if missed:
 *
 *   1. The SDMMC I/O pads are powered by an internal LDO (channel 4). Without
 *      enabling it the card never answers and sdmmc_card_init() times out.
 *   2. The card is on SDMMC Slot 0 (CLK=43, CMD=44, D0..D3=39..42). Slot 1 is
 *      wired to the on-board ESP32-C6 for ESP-Hosted.
 *
 * If your application already mounts a card, delete this file, remove the
 * l2d_port_* overrides below, and pass absolute paths to whatever mount point
 * you use: the component's default hooks accept any VFS path.
 * ------------------------------------------------------------------------- */

#include <stdio.h>

#include "esp_err.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"

#include "live2d_p4_port.h"
#include "sd_card.h"

#define SD_TAG      "sd_card"

#define SD_MOUNT_POINT "/sdcard"
#define SD_PIN_CLK 43
#define SD_PIN_CMD 44
#define SD_PIN_D0  39
#define SD_PIN_D1  40
#define SD_PIN_D2  41
#define SD_PIN_D3  42

static volatile bool        s_sd_mounted;
static sdmmc_card_t        *s_sd_card;
static sd_pwr_ctrl_handle_t s_sd_pwr;

bool sd_card_mount(void)
{
    if (s_sd_mounted) return true;

    /* ---- internal LDO for the SDMMC pads (LDO_VO4 on the P4) ------------ */
    if (s_sd_pwr == NULL) {
        const sd_pwr_ctrl_ldo_config_t ldo_cfg = { .ldo_chan_id = 4 };
        esp_err_t lerr = sd_pwr_ctrl_new_on_chip_ldo(&ldo_cfg, &s_sd_pwr);
        if (lerr != ESP_OK) {
            ESP_LOGW(SD_TAG, "SD LDO init failed: %s", esp_err_to_name(lerr));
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
        ESP_LOGW(SD_TAG, "SD mount failed: %s - model cannot be loaded",
                 esp_err_to_name(err));
        s_sd_card = NULL;
        return false;
    }

    s_sd_mounted = true;
    ESP_LOGI(SD_TAG, "SD card mounted at %s (%.1f MB)",
             SD_MOUNT_POINT, (double)s_sd_card->csd.capacity / 2048.0);
    return true;
}

bool sd_card_mounted(void)
{
    return s_sd_mounted;
}

/* ===========================================================================
 * l2d_port_* overrides
 *
 * The component ships weak defaults for all of these; defining them here makes
 * the linker pick ours. Only these three are worth overriding in the demo — the
 * NVS-backed settings default is exactly what a demo wants.
 * ========================================================================= */

/* Called once by l2d_create(), before the renderer reads any setting or model. */
esp_err_t l2d_port_init(void)
{
    sd_card_mount();
    return ESP_OK;
}

/* The renderer reads a model as 6..7 separate files and calls acquire() once
 * before that group, release() once after. In the full application these
 * coordinate with a USB-MSC handover task that may unmount the volume at any
 * moment; this demo never hands the card to a USB host, so acquire() only
 * reports availability. Returning false would make the renderer skip the load
 * and keep drawing the previous frame instead of failing. */
bool l2d_port_sd_acquire(void)
{
    return s_sd_mounted;
}

void l2d_port_sd_release(void)
{
}

bool l2d_port_sd_ready(void)
{
    return s_sd_mounted;
}

/* ---------------------------------------------------------------------------
 * live2d_port_default.c — default implementation of the port hooks.
 *
 * Every symbol here is weak. If your project defines a strong function with the
 * same name, yours is linked and this one is discarded -- no build flags, no
 * config options, no registration call. See live2d_p4_port.h for the contract
 * and for the reasons you might want to override something.
 * ------------------------------------------------------------------------- */

#include <string.h>

#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "live2d_p4_port.h"

static const char *TAG = "live2d";

#define NVS_NAMESPACE "live2d"

static bool s_nvs_ready;

/* ------------------------------ settings --------------------------------- */

__attribute__((weak)) esp_err_t l2d_port_settings_init(void)
{
    if (s_nvs_ready) {
        return ESP_OK;
    }
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* Erased or migrated by an older IDF: wipe and retry once. Losing the
         * renderer's three keys is harmless, they all have defaults. */
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    if (err == ESP_OK) {
        s_nvs_ready = true;
    } else {
        ESP_LOGW(TAG, "NVS unavailable (%s); settings will not persist",
                 esp_err_to_name(err));
    }
    return err;
}

static esp_err_t nvs_open_rw(nvs_handle_t *h)
{
    if (!s_nvs_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    return nvs_open(NVS_NAMESPACE, NVS_READWRITE, h);
}

__attribute__((weak)) bool l2d_port_settings_get_bool(const char *key, bool def)
{
    nvs_handle_t h;
    if (nvs_open_rw(&h) != ESP_OK) {
        return def;
    }
    uint8_t v = def ? 1 : 0;
    esp_err_t err = nvs_get_u8(h, key, &v);
    nvs_close(h);
    return err == ESP_OK ? v != 0 : def;
}

__attribute__((weak)) esp_err_t l2d_port_settings_set_bool(const char *key, bool val)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open_rw(&h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(h, key, val ? 1 : 0);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

__attribute__((weak)) int32_t l2d_port_settings_get_i32(const char *key, int32_t def)
{
    nvs_handle_t h;
    if (nvs_open_rw(&h) != ESP_OK) {
        return def;
    }
    int32_t v = def;
    esp_err_t err = nvs_get_i32(h, key, &v);
    nvs_close(h);
    return err == ESP_OK ? v : def;
}

__attribute__((weak)) esp_err_t l2d_port_settings_set_i32(const char *key, int32_t val)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open_rw(&h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_i32(h, key, val);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

__attribute__((weak)) bool l2d_port_settings_get_str(const char *key, char *out,
        size_t out_len, const char *def)
{
    if (out == NULL || out_len == 0) {
        return false;
    }
    nvs_handle_t h;
    if (nvs_open_rw(&h) != ESP_OK) {
        if (def) {
            strlcpy(out, def, out_len);
        } else {
            out[0] = '\0';
        }
        return false;
    }
    size_t len = out_len;
    esp_err_t err = nvs_get_str(h, key, out, &len);
    nvs_close(h);
    if (err == ESP_OK) {
        return true;
    }
    if (def) {
        strlcpy(out, def, out_len);
    } else {
        out[0] = '\0';
    }
    return false;
}

__attribute__((weak)) esp_err_t l2d_port_settings_set_str(const char *key, const char *val)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open_rw(&h);
    if (err != ESP_OK) {
        return err;
    }
    /* An empty string is stored as a one-byte NUL, which nvs_get_str() then
     * returns as "" -- indistinguishable from absent, and that is fine: every
     * caller treats "no value" and "empty value" the same way. */
    err = nvs_set_str(h, key, val != NULL ? val : "");
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

/* ------------------------------ storage ---------------------------------- *
 * No ownership: the application mounts whatever it likes and this layer just
 * lets fopen() reach it. Acquire always succeeds, so a project with no card at
 * all still boots and simply logs that the model could not be opened.
 */

__attribute__((weak)) bool l2d_port_sd_acquire(void)
{
    return true;
}

__attribute__((weak)) void l2d_port_sd_release(void)
{
}

__attribute__((weak)) bool l2d_port_sd_ready(void)
{
    return true;
}

/* ------------------------------ platform --------------------------------- */

__attribute__((weak)) esp_err_t l2d_port_init(void)
{
    return l2d_port_settings_init();
}

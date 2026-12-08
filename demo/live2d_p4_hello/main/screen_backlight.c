#include "screen_backlight.h"

#include <stdbool.h>
#include "driver/gpio.h"
#include "driver/ledc.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "live2d_p4_port.h"

#define BACKLIGHT_GPIO          GPIO_NUM_20
#define BACKLIGHT_LEDC_MODE     LEDC_LOW_SPEED_MODE
#define BACKLIGHT_LEDC_TIMER    LEDC_TIMER_0
#define BACKLIGHT_LEDC_CHANNEL  LEDC_CHANNEL_0
#define BACKLIGHT_DUTY_BITS     10
#define BACKLIGHT_DUTY_MAX      ((1U << BACKLIGHT_DUTY_BITS) - 1U)
#define BACKLIGHT_PWM_HZ        20000

static const char *TAG = "screen_backlight";
static portMUX_TYPE s_brightness_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_initialized;
static uint32_t s_brightness = 100;

esp_err_t screen_backlight_init(void)
{
    if (s_initialized) return ESP_OK;

    const ledc_timer_config_t timer_config = {
        .speed_mode = BACKLIGHT_LEDC_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = BACKLIGHT_LEDC_TIMER,
        .freq_hz = BACKLIGHT_PWM_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer_config), TAG, "LEDC timer init failed");

    const ledc_channel_config_t channel_config = {
        .gpio_num = BACKLIGHT_GPIO,
        .speed_mode = BACKLIGHT_LEDC_MODE,
        .channel = BACKLIGHT_LEDC_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = BACKLIGHT_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
    };
    ESP_RETURN_ON_ERROR(ledc_channel_config(&channel_config), TAG, "LEDC channel init failed");

    int32_t saved_brightness = l2d_port_settings_get_i32("scr_brightness", 100);
    if (saved_brightness < 0) saved_brightness = 0;
    if (saved_brightness > 100) saved_brightness = 100;
    portENTER_CRITICAL(&s_brightness_lock);
    s_brightness = (uint32_t)saved_brightness;
    portEXIT_CRITICAL(&s_brightness_lock);
    s_initialized = true;

    ESP_LOGI(TAG, "Backlight PWM ready on GPIO%d (%lu%%)", BACKLIGHT_GPIO,
             (unsigned long)s_brightness);
    return ESP_OK;
}

esp_err_t screen_backlight_set(uint32_t percent)
{
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    if (percent > 100) return ESP_ERR_INVALID_ARG;

    uint32_t duty = (percent * BACKLIGHT_DUTY_MAX) / 100U;
    ESP_RETURN_ON_ERROR(ledc_set_duty(BACKLIGHT_LEDC_MODE, BACKLIGHT_LEDC_CHANNEL, duty),
                        TAG, "LEDC duty update failed");
    ESP_RETURN_ON_ERROR(ledc_update_duty(BACKLIGHT_LEDC_MODE, BACKLIGHT_LEDC_CHANNEL),
                        TAG, "LEDC duty apply failed");

    portENTER_CRITICAL(&s_brightness_lock);
    s_brightness = percent;
    portEXIT_CRITICAL(&s_brightness_lock);
    return ESP_OK;
}

uint32_t screen_backlight_get(void)
{
    portENTER_CRITICAL(&s_brightness_lock);
    uint32_t brightness = s_brightness;
    portEXIT_CRITICAL(&s_brightness_lock);
    return brightness;
}

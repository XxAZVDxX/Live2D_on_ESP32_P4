#pragma once

#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t screen_backlight_init(void);
esp_err_t screen_backlight_set(uint32_t percent);
uint32_t screen_backlight_get(void);

#ifdef __cplusplus
}
#endif

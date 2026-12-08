# live2d_manager.c is copied from the full application and includes its
# dependencies by their original bare names:
#
#   "live2d_manager.h"   -> main/          (real)
#   "screen_backlight.h" -> main/          (real)
#   "settings.h"         -> main/shims/    (NVS-backed stand-in)
#   "storage.h"          -> main/shims/    (SD-card stand-in)
#   "bg_data.h"          -> main/shims/    (only `hiyori_bg_names`)
#
# So "shims" must be on the include path. It shadows nothing real, because the
# modules it replaces are simply not compiled into this demo.

idf_component_register(
    SRCS "main.c"
         "screen_backlight.c"
         "live2d_manager.c"
         "shims/shims.c"
    INCLUDE_DIRS
         "."
         "live2d"
         "shims"
    REQUIRES
         esp_lcd
         esp_lcd_touch
         esp_lcd_st7102
         esp_lcd_touch_st7123
         esp_lvgl_port
         driver
         nvs_flash
         fatfs
         vfs
         esp_driver_sdmmc
         esp_driver_gpio
         esp_driver_ledc
         esp_driver_i2c
         esp_mm
)

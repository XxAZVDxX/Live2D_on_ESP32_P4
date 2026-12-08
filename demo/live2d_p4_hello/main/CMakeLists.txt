# The Live2D renderer lives in the `live2d_p4` component (components/live2d_p4
# at the repo root), pulled in as a managed dependency through
# main/idf_component.yml. This project only holds board glue:
#
#   main.c             panel + LVGL + touch + frame hand-off
#   screen_backlight.c backlight (LEDC on GPIO20)
#   sd_card.c          SD mount + the three l2d_port_* overrides
#
# No renderer source is compiled here — bench it against the upstream copy by
# changing the dependency spec, not by copying files in.

idf_component_register(
    SRCS "main.c"
         "screen_backlight.c"
         "sd_card.c"
    INCLUDE_DIRS
         "."
    REQUIRES
         live2d_p4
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

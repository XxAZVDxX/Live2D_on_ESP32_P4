# live2d_p4 — Live2D Cubism model renderer for ESP32-P4
#
# Deliberately narrow dependency set: the renderer touches no panel, no touch
# controller, no LVGL and no filesystem. It rasterises into its own PSRAM
# framebuffers and hands them out through the public API, so a consumer decides
# where the pixels end up.

idf_component_register(
    SRCS
        "live2d_manager.c"
        "live2d_port_default.c"

    INCLUDE_DIRS
        "include"

    PRIV_INCLUDE_DIRS
        "priv_include"

    REQUIRES
        esp_mm              # esp_cache.h — cache writeback of the vertex buffers
        esp_lcd             # esp_lcd_panel_ops.h, esp_lcd_mipi_dsi.h

    PRIV_REQUIRES
        esp_driver_ppa      # driver/ppa.h — SRM scale/rotate pass
        esp_timer           # esp_timer_get_time()
        esp_hw_support      # heap_caps_*
        nvs_flash           # live2d_port_default.c persistence
        freertos
)

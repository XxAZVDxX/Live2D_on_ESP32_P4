"""
PlatformIO pre-script: keep the MIPI-DSI driver objects in internal RAM.

The problem
-----------
On this board the LCD panel fails to initialise and the firmware reboots in an
endless loop:

    E dw-gdma: dw_gdma_channel_register_event_callbacks(675): user context not in internal RAM
    E lcd.dsi.dpi: dpi_panel_create_dma_link(155): register DMA callbacks failed
    E lcd.dsi.dpi: esp_lcd_new_panel_dpi(281): initialize DMA link failed
    E st7102: esp_lcd_new_panel_st7102_mipi(106): create MIPI DPI panel failed
    ESP_ERROR_CHECK failed: esp_err_t 0x102 (ESP_ERR_INVALID_ARG) ...

`esp_lcd_panel_dpi.c` passes its own `esp_lcd_dpi_panel_t` allocation to
`dw_gdma_channel_register_event_callbacks()` as the callback `user_data`. When
`CONFIG_DW_GDMA_ISR_IRAM_SAFE` is enabled - which happens automatically as soon
as any camera controller turns on `CONFIG_CAM_CTLR_*_ISR_CACHE_SAFE` -
`dw_gdma.c` refuses any `user_data` that does not live in internal RAM.

Where that allocation ends up is decided by `DSI_MEM_ALLOC_CAPS` in
`components/esp_lcd/dsi/mipi_dsi_priv.h`:

    #if CONFIG_LCD_DSI_ISR_IRAM_SAFE
    #define DSI_MEM_ALLOC_CAPS      (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
    #else
    #define DSI_MEM_ALLOC_CAPS      MALLOC_CAP_DEFAULT
    #endif

`MALLOC_CAP_DEFAULT` is served from PSRAM: the PSRAM heap is registered late and
is therefore pushed onto the head of the heap list, and its capability priority
0 already includes `MALLOC_CAP_DEFAULT`. The DSI objects consequently land above
0x48000000 and `esp_ptr_internal()` returns false.

Why the obvious fixes do not work
---------------------------------
* Enabling `CONFIG_LCD_DSI_ISR_IRAM_SAFE` does move the DSI object into internal
  RAM, but `esp_lcd_dpi_panel_register_event_callbacks()` then also validates the
  *user* callbacks. `esp_lvgl_port` passes
  `lvgl_port_flush_dpi_panel_ready_callback` (not `IRAM_ATTR` unless
  `CONFIG_LCD_RGB_ISR_IRAM_SAFE` is set) together with an `lv_display_t *` that
  `lv_conf.h` allocates from PSRAM, so initialisation just fails one step later.
* Turning off the camera's `*_ISR_CACHE_SAFE` options only hides the problem:
  Kconfig `select` keeps `DW_GDMA_ISR_IRAM_SAFE` on, at the price of losing the
  camera's cache-safe ISR.
* Growing `CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL` cannot help either, because
  that pool's capability priority 0 does not contain `MALLOC_CAP_DEFAULT`.
* IDF v5.5 solves this properly with `CONFIG_LCD_DSI_OBJ_FORCE_INTERNAL`, but
  that symbol does not exist in v5.4. This project was originally configured for
  v5.5.2 and downgraded to v5.4.2, which is exactly when the protection vanished.

The fix
-------
Restore the v5.5 semantics locally: allocate the DSI driver objects from internal
RAM unconditionally. `CONFIG_LCD_DSI_ISR_IRAM_SAFE` stays disabled, so
`esp_lcd_dpi_panel_register_event_callbacks()` keeps skipping its IRAM checks and
the LVGL display context may remain in PSRAM.

The header belongs to the shared `framework-espidf` package rather than to this
repository, so the edit is re-applied by this script on every build instead of
being committed.
"""

import os
import re
import sys

Import("env")  # noqa: F821  (injected by PlatformIO)

HEADER = os.path.join("components", "esp_lcd", "dsi", "mipi_dsi_priv.h")

MARKER = "patch_dsi_priv"

# Only the `#else` branch defines the macro this way, so the pattern is unique.
PATTERN = re.compile(r"^#define\s+DSI_MEM_ALLOC_CAPS\s+MALLOC_CAP_DEFAULT[ \t]*$", re.MULTILINE)

REPLACEMENT = (
    "/* %s: must stay in internal RAM, `dw_gdma` rejects a callback user\n"
    " * data pointer in PSRAM while CONFIG_DW_GDMA_ISR_IRAM_SAFE is on. IDF v5.5\n"
    " * does this via CONFIG_LCD_DSI_OBJ_FORCE_INTERNAL, absent in v5.4. */\n"
    "#define DSI_MEM_ALLOC_CAPS      (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)"
) % MARKER


def _header_path():
    """Locate mipi_dsi_priv.h inside the installed framework-espidf package."""
    bases = []

    try:
        package_dir = env.PioPlatform().get_package_dir("framework-espidf")  # noqa: F821
    except Exception:  # the package may simply not be installed
        package_dir = None
    if package_dir:
        bases.append(package_dir)

    idf_path = env.subst("$IDF_PATH") or os.environ.get("IDF_PATH", "")  # noqa: F821
    if idf_path:
        bases.append(idf_path)

    for base in bases:
        header = os.path.join(base, HEADER)
        if os.path.isfile(header):
            return header

    return None


def _run():
    header = _header_path()
    if not header:
        sys.stderr.write(
            "patch_dsi_priv: cannot locate %s in the framework-espidf package, skipping\n" % HEADER
        )
        return

    with open(header, "r", encoding="utf8") as fp:
        content = fp.read()

    if MARKER in content:
        print("patch_dsi_priv: %s is already patched" % header)
        return

    patched, count = PATTERN.subn(REPLACEMENT, content)
    if count != 1:
        sys.stderr.write(
            "patch_dsi_priv: unexpected DSI_MEM_ALLOC_CAPS definition in %s, leaving it untouched\n"
            % header
        )
        return

    with open(header, "w", encoding="utf8") as fp:
        fp.write(patched)

    print("patch_dsi_priv: forced the MIPI-DSI objects into internal RAM in %s" % header)


_run()

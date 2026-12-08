# Notices

## What the CC BY-NC 4.0 licence covers

Everything in this repository that was written for this project:

| Path | What it is |
|---|---|
| `components/live2d_p4/` | the renderer, its public API and the port hooks |
| `demo/live2d_p4_hello/main/` | board glue: panel init, LVGL, touch, frame pump, SD mount |
| `demo/live2d_p4_hello/tools/` | build-time patches applied to ESP-IDF |
| `demo/live2d_p4_hello/sdkconfig.defaults`, `partitions.csv`, `platformio.ini` | build configuration |

Copyright (C) 2026 CYK (XxAZVDxX). Free to use, share and modify for any
**non-commercial** purpose, provided you credit the author and link back to
<https://github.com/XxAZVDxX/Live2D_on_ESP32_P4>. See [LICENSE](LICENSE).

**Commercial use requires a separate licence** — open an issue at
<https://github.com/XxAZVDxX/Live2D_on_ESP32_P4/issues>.

## What it does NOT cover

### Espressif panel driver — Apache-2.0

`demo/live2d_p4_hello/components/esp_lcd_st7102/` is Espressif Systems'
`esp_lcd_st7102` driver, redistributed unmodified:

    SPDX-FileCopyrightText: 2023-2024 Espressif Systems (Shanghai) CO LTD
    SPDX-License-Identifier: Apache-2.0

It stays under Apache-2.0. The non-commercial restriction above does not apply
to it, and you may use it under Apache-2.0 alone.

### Bundled model — Live2D "Haru"

`demo/live2d_p4_hello/sdcard/live2d/haru.*` is the Haru sample model from
Live2D Inc.'s Cubism SDK for Native. It is redistributed under Live2D's
sample-model terms, which allow commercial use — the restriction above does not
reach it. Full text and upstream links:
[demo/live2d_p4_hello/NOTICE.md](demo/live2d_p4_hello/NOTICE.md).

Delete `sdcard/live2d/` and supply your own model if you prefer.

### Everything else

LVGL, `esp_lvgl_port`, `esp_lcd_touch_st7123`, the pioarduino platform and
ESP-IDF are not part of this repository. They are fetched by the component
manager and keep their own licences (MIT / Apache-2.0).

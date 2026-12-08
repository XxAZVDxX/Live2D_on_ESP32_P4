# Live2D on ESP32-P4

[![Platform](https://img.shields.io/badge/platform-ESP32--P4-blue)](https://www.espressif.com/en/products/socs/esp32-p4)
[![UI](https://img.shields.io/badge/UI-LVGL-orange)](https://lvgl.io/)
[![Screen](https://img.shields.io/badge/display-480%C3%97800%20MIPI-brightgreen)]()
[![Licence](https://img.shields.io/badge/licence-CC%20BY--NC%204.0-lightgrey)](LICENSE)

**English** | [中文](README.zh.md)

A lightweight real-time Live2D (Cubism 3) renderer for the **ESP32-P4**, driving
a 480×800 MIPI-DSI touch panel. It is plain C: parse a pre-baked model, evaluate
parameters and CubismPose, deform the mesh, rasterise through the PPA and hand
the result straight to the framebuffer — no Cubism Core, no external runtime.

---

## Demos

| YouTube | Bilibili |
|:---:|:---:|
| [![YouTube](https://img.shields.io/badge/YouTube-Watch%20the%20short-red?logo=youtube&logoColor=white)](https://www.youtube.com/shorts/IKaAJqeQ7i8?feature=share) | [![Bilibili](https://img.shields.io/badge/Bilibili-Watch%20the%20demo-fb7299?logo=bilibili&logoColor=white)](https://www.bilibili.com/video/BV1Axgg6aEfV?t=5.9) |

---

## Hardware

- **Board** — ESP32-P4-C6 module from [yuyinglcd](https://www.yuyinglcd.com/):
  16 MB flash, ≥16 MB PSRAM
- **Display** — 4.3″ 480×800 TFT touchscreen, MIPI-DSI, from
  [yuyinglcd](https://yuyinglcd.com/ch/products/1/4/549)
- **Storage** — a microSD card holding the model files

---

## Features

- Real-time Live2D rendering at ~20 fps at full 480×800, with a scalable render
  resolution (240×400 or 120×200, upscaled by the PPA) to trade detail for speed
- **Zero-copy** — the LVGL draw buffer *is* the DSI framebuffer
- **Touch tracking** — the model's head and eyes follow your finger
- Motions, blinks, breathing and idle animation baked into the model
- About 877 KB of flash and 35 KB of internal RAM

---

## Component

The renderer ships as an ESP-IDF managed component,
**[`components/live2d_p4`](components/live2d_p4)** (ESP-IDF ≥ 5.5, target
`esp32p4`). Add one block to your `idf_component.yml`:

```yaml
dependencies:
  live2d_p4:
    git: https://github.com/XxAZVDxX/Live2D_on_ESP32_P4.git
    path: components/live2d_p4
    version: v1.2.0          # a git ref, not a semver range
```

Then call it:

```c
#include "live2d_p4.h"

l2d_create();
l2d_switch_to("/sdcard/live2d/haru.l2d",
              "/sdcard/live2d/haru_tex.rgb565", "/sdcard/live2d/haru_tex.alpha",
              NULL, NULL, NULL, NULL, NULL);

for (;;) {
    const void *fb = l2d_get_frame_buffer();
    if (fb) {
        present(fb);            // LVGL, DSI framebuffer, ...
        l2d_frame_consumed();   // hand the buffer back to the render loop
    }
    vTaskDelay(pdMS_TO_TICKS(10));
}
```

Settings and SD access go through the weak hooks in `live2d_p4_port.h`: define
strong versions of the ones you need and the component picks them up
automatically.

- [Component README](components/live2d_p4/README.md)
- [`include/live2d_p4.h`](components/live2d_p4/include/live2d_p4.h) — API
- [`include/live2d_p4_port.h`](components/live2d_p4/include/live2d_p4_port.h) —
  port hooks

---

## Demo

**[`demo/live2d_p4_hello`](demo/live2d_p4_hello)** is a complete PlatformIO
project that consumes the component — the reference for how your own firmware
should use it. An animated model on the same 480×800 panel, with touch head and
eye tracking.

```sh
git clone https://github.com/XxAZVDxX/Live2D_on_ESP32_P4.git
cd Live2D_on_ESP32_P4/demo/live2d_p4_hello
pio run --target upload
```

The first build downloads the pioarduino platform, ESP-IDF and LVGL — roughly
1 GB and a few minutes. Copy `demo/live2d_p4_hello/sdcard/live2d/` to a FAT32
card first, otherwise the demo boots to a flat background.

- [English README](demo/live2d_p4_hello/README.md) · [中文说明](demo/live2d_p4_hello/README.zh.md)
- **Converting your own model** — the renderer wants raw RGB565 planes with a
  separate alpha channel, not `.moc3` + `.png`. Use
  [ESP32_P4_Live2D_Convert_Tools_App](https://github.com/XxAZVDxX/ESP32_P4_Live2D_Convert_Tools_App)

---

## Licence

**[CC BY-NC 4.0](LICENSE)** for the component and the board glue.

* Free to use, share and modify for **non-commercial** purposes.
* **Credit required** — name the author and link back to this repository.
* **Commercial use needs a separate licence** — open an issue.

The bundled model is Live2D's **Haru** sample and stays under the Cubism SDK
sample-model terms, which allow commercial use. The `esp_lcd_st7102` panel
driver is Espressif's, under Apache-2.0. Neither is restricted by the above —
see [NOTICE.md](NOTICE.md). No Cubism Core binary is included or required.

# Live2D on ESP32-P4

[![Platform](https://img.shields.io/badge/platform-ESP32--P4-blue)](https://www.espressif.com/en/products/socs/esp32-p4)
[![UI](https://img.shields.io/badge/UI-LVGL-orange)](https://lvgl.io/)
[![Screen](https://img.shields.io/badge/display-4.3--inch%20MIPI-brightgreen)]()

A lightweight, real-time Live2D avatar renderer running on the **ESP32-P4** microcontroller with an 800×480 MIPI touch display.

---

## Demos

| YouTube | Bilibili |
|---------|----------|
| [![YouTube Short](https://img.youtube.com/vi/IKaAJqeQ7i8/0.jpg)](https://www.youtube.com/shorts/IKaAJqeQ7i8?feature=share) | [![Bilibili](https://i.imgur.com/placeholder.png)](https://www.bilibili.com/video/BV1Axgg6aEfV?t=5.9) |

---

## Hardware

- **Board**: ESP32-P4-C6-Module (from [yuyinglcd](https://www.yuyinglcd.com/))
- **Display**: 4.3‑inch TFT touchscreen, 800×480, MIPI DSI interface (from [yuyinglcd](https://yuyinglcd.com/ch/products/1/4/549))

---

## Features

- ✅ Real‑time Live2D model rendering
- ✅ Touch‑based interaction (drag, tap, etc.)
- ✅ Smooth 30 to 60 FPS animation on LVGL canvas
- ✅ MIPI DSI display driver integration

---

## Component

The renderer ships as an ESP-IDF managed component: **[`components/live2d_p4`](components/live2d_p4)**.
Add one block to your `idf_component.yml`:

```yaml
dependencies:
  live2d_p4:
    git: https://github.com/XxAZVDxX/Live2D_on_ESP32_P4.git
    path: components/live2d_p4
    version: v1.1.0          # a git ref, not a semver range
```

Then call it:

```c
#include "live2d_p4.h"

l2d_create();
l2d_switch_to("/sdcard/live2d/haru.l2d",
              "/sdcard/live2d/haru_tex.rgb565", "/sdcard/live2d/haru_tex.alpha",
              NULL, NULL, NULL, NULL, NULL);
```

Frames are pulled with `l2d_get_frame_buffer()` and acked with
`l2d_frame_consumed()`. Settings and SD access go through the weak hooks in
`live2d_p4_port.h`, which your application overrides as needed.

- [Component README](components/live2d_p4/README.md) · API in
  [`include/live2d_p4.h`](components/live2d_p4/include/live2d_p4.h)

## Demo

**[`demo/live2d_p4_hello`](demo/live2d_p4_hello)** is a complete PlatformIO
project that consumes the component: an animated Live2D model on the same
480×800 MIPI-DSI panel, with touch head/eye tracking, in about 880 KB of flash
and 35 KB of internal RAM.

```sh
git clone https://github.com/XxAZVDxX/Live2D_on_ESP32_P4.git
cd Live2D_on_ESP32_P4/demo/live2d_p4_hello
pio run --target upload
```

The renderer is plain C: it parses a pre-baked model, evaluates parameters and
CubismPose, deforms the mesh, rasterises through the PPA, and hands the result
straight to the DSI framebuffer — zero-copy, no Cubism Core, no external runtime.

- [English README](demo/live2d_p4_hello/README.md) · [中文说明](demo/live2d_p4_hello/README.zh.md)
- Converting your own model:
  [ESP32_P4_Live2D_Convert_Tools_App](https://github.com/XxAZVDxX/ESP32_P4_Live2D_Convert_Tools_App)

---

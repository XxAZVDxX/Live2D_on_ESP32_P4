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

## Source code

The full product firmware (OS, UI, Wi-Fi, OTA) is not published here, but the
whole rendering stack is: **[`demo/live2d_p4_hello`](demo/live2d_p4_hello)** is a
self-contained PlatformIO project that draws an animated Live2D model on the
same 480×800 MIPI-DSI panel, with touch head/eye tracking, in about 900 KB of
flash and 35 KB of internal RAM.

```sh
git clone https://github.com/XxAZVDxX/Live2D_on_ESP32_P4.git
cd Live2D_on_ESP32_P4/demo/live2d_p4_hello
pio run --target upload
```

The renderer (`main/live2d_manager.c`) is plain C: it parses a pre-baked model,
evaluates parameters and CubismPose, deforms the mesh, rasterises through the
PPA, and hands the result straight to the DSI framebuffer — zero-copy, no Cubism
Core, no external runtime.

- [English README](demo/live2d_p4_hello/README.md) · [中文说明](demo/live2d_p4_hello/README.zh.md)
- Converting your own model:
  [ESP32_P4_Live2D_Convert_Tools_App](https://github.com/XxAZVDxX/ESP32_P4_Live2D_Convert_Tools_App)

---

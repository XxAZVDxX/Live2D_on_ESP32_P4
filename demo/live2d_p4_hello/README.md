# Live2D on ESP32-P4 — minimal demo

**English** | [中文](README.zh.md)

Draws an animated Live2D (Cubism 3) model on a 480×800 MIPI-DSI panel at 20 fps
with an ESP32-P4, using ~7 % of RAM and ~5 % of flash. Touch the screen and the
model's head and eyes follow your finger.

This folder is a complete, self-contained PlatformIO project — clone it and run
`pio run`. The renderer is trimmed down to only what this demo uses; everything
board-specific lives in `main/main.c` and `main/shims/`.

```
demo/live2d_p4_hello/
├── platformio.ini            build config
├── CMakeLists.txt            project entry
├── sdkconfig.defaults        required IDF config (do not drop these)
├── partitions.csv
├── NOTICE.md                 licence + bundled-model terms
├── main/
│   ├── main.c                ← the only file you should want to read
│   ├── CMakeLists.txt
│   ├── idf_component.yml
│   ├── live2d_manager.c/.h   the renderer
│   ├── screen_backlight.c/.h
│   ├── st7102_init_cmds.h
│   ├── live2d/
│   │   └── l2d_embedded_model.h
│   └── shims/                ← the 11 symbols the renderer needs
│       ├── shims.c
│       ├── settings.h        NVS key/value
│       ├── storage.h         SD card
│       └── bg_data.h         just `hiyori_bg_names`
├── components/esp_lcd_st7102/  panel driver
├── sdcard/live2d/            put these on your SD card
└── tools/                    build patches + model converter
```

## Features

- Renders a pre-baked Live2D model from SD at 480×800, 20 fps
- Touch head/eye tracking (ST7123, 20 ms polling)
- Motions, blinks, breathing and idle animation baked into the model
- No Cubism Core, no external runtime — the renderer is plain C in this repo

## Hardware

ESP32-P4 (16 MB flash, ≥16 MB PSRAM) with the 4.0" 480×800 ST7102 MIPI-DSI
board, plus a microSD card.

| Signal | GPIO |
|---|---|
| MIPI-DSI | 2 lanes, 820 Mbps |
| Backlight (PWM) | 20 |
| Touch I²C SCL / SDA | 8 / 7 |
| SD (SDMMC slot 0) | CLK 43, CMD 44, D0–D3 39–42 |

The MIPI-DSI PHY needs LDO channel 3 at 2500 mV, and the SD pads need LDO
channel 4. Both are already handled in `main.c` and `shims.c`.

## Build

Requirements: [PlatformIO Core](https://docs.platformio.org/en/latest/core/install.html)
(`pip install platformio`). The first build downloads the pioarduino platform,
ESP-IDF and the LVGL components — roughly 1 GB and a few minutes.

```sh
pio run                        # compile
pio run --target upload        # flash
pio device monitor             # logs (115200)
```

Healthy boot looks like this:

```
I (xxx) st7102: Panel initialized
I (xxx) main: ZERO-COPY OK: LVGL draw buffer IS the DSI framebuffer
I (xxx) shims: SD card mounted at /sdcard
I (xxx) main: model loaded: haru
I (xxx) main: frames=120 model=1 bg=0 res=1 psram free=...
```

`ZERO-COPY OK` matters — if it says `STILL COPYING`, LVGL allocated its own draw
buffers and you lose ~30 % of the frame budget to a `memcpy`, with visible
tearing.

## Model files

Copy `sdcard/live2d/` to `/sdcard/live2d/` on a FAT32 card:

```
haru.l2d            160 KB   model geometry + parts
haru.motion         570 KB   motion / expression data
haru_tex.rgb565     128 KB   texture page 0, RGB565
haru_tex.alpha       64 KB   texture page 0, alpha
haru_tex1.*                  page 1
haru_tex2.*                  page 2
```

Without a card the demo still boots and shows the background colour.

### Converting your own model

The renderer wants raw `RGB565` + separate alpha planes, not Live2D's `.moc3` +
`.png` layout. Use the converter app — load a model, pick a page size, and it
writes everything ready for `/sdcard/live2d/`:

> **[XxAZVDxX/ESP32_P4_Live2D_Convert_Tools_App](https://github.com/XxAZVDxX/ESP32_P4_Live2D_Convert_Tools_App.git)**

Or the bundled command-line equivalent:

```sh
./tools/make_live2d_folder.command <your-model-folder> 512 <name>
```

Textures must be square, 256 / 512 / 1024 px. Then point the `MODEL_*` defines
in `main.c` at your files; leave page 1/2 as `""` if the model has only one page.

## Licence

Own code for the renderer and panel driver. The bundled model is Live2D's
**Haru** sample, redistributed under the Cubism SDK sample-model terms — see
[NOTICE.md](NOTICE.md). No Cubism Core binary is included or needed.

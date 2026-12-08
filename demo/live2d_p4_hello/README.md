# Live2D on ESP32-P4 — minimal demo

**English** | [中文](README.zh.md)

Draws an animated Live2D (Cubism 3) model on a 480×800 MIPI-DSI panel at 20 fps
with an ESP32-P4, using ~7 % of RAM and ~5 % of flash. Touch the screen and the
model's head and eyes follow your finger.

This folder is a complete PlatformIO project, but it no longer contains the
renderer: the renderer is the **`live2d_p4` managed component**, pulled in by
`main/idf_component.yml`. Everything left in `main/` is board glue, and reading
it is the point of the demo — this is how you consume the component.

```
demo/live2d_p4_hello/
├── platformio.ini            build config
├── CMakeLists.txt            project entry
├── sdkconfig.defaults        required IDF config (do not drop these)
├── partitions.csv
├── NOTICE.md                 licence + bundled-model terms
├── main/
│   ├── main.c                ← panel, LVGL, touch, frame pump (~450 lines)
│   ├── sd_card.c/.h          ← the port overrides: SD mount + mutex
│   ├── screen_backlight.c/.h
│   ├── st7102_init_cmds.h
│   ├── idf_component.yml     ← the live2d_p4 dependency
│   └── live2d/
│       └── l2d_embedded_model.h
├── components/esp_lcd_st7102/  panel driver
├── sdcard/live2d/            put these on your SD card
└── tools/                    build patches (patched into ESP-IDF at build time)
```

## The dependency

```yaml
dependencies:
  live2d_p4:
    git: https://github.com/XxAZVDxX/Live2D_on_ESP32_P4.git
    path: components/live2d_p4
    version: v1.2.0          # a git ref, not a semver range
    override_path: "../../../components/live2d_p4"   # use the local copy
```

`override_path` makes the build use the copy in this checkout, so a change under
`components/live2d_p4/` takes effect immediately. Delete that line to build
exactly what is published.

## What the demo has to supply

The component never touches the SD card or the panel itself. It ships weak
defaults for the two things it needs from the application, and `main/sd_card.c`
overrides them:

| Override | Why the demo needs its own |
|---|---|
| `l2d_port_init()` | mounts the SD card at `/sdcard` (LDO ch4, SDMMC slot 0) |
| `l2d_port_sd_acquire()` / `_release()` | takes a mutex around multi-file model reads |
| `l2d_port_sd_ready()` | reports the real mount state |

Settings stay on the component's default (NVS namespace `live2d`) — the demo
does not override those. See
[`components/live2d_p4/include/live2d_p4_port.h`](../../components/live2d_p4/include/live2d_p4_port.h).

## Features

- Renders a pre-baked Live2D model from SD at 480×800, 20 fps
- Touch head/eye tracking (ST7123, 20 ms polling)
- Motions, blinks, breathing and idle animation baked into the model
- No Cubism Core, no external runtime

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
channel 4. Both are handled in `main.c` and `sd_card.c`.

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
I (xxx) sd_card: SD card mounted at /sdcard
I (xxx) live2d: model loaded: haru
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

Textures must be square, 256 / 512 / 1024 px. Then point the `l2d_switch_to()`
call in `main.c` at your files; leave page 1/2 as `NULL` if the model has only
one page.

## Licence

**CC BY-NC 4.0** for the component and this demo's original code: free for
non-commercial use, credit required. Commercial use needs a separate licence.
The bundled **Haru** model is a separate case — it is Live2D Inc.'s sample,
redistributed under the Cubism SDK sample-model terms. The `esp_lcd_st7102`
panel driver is Espressif's, under Apache-2.0. See [NOTICE.md](NOTICE.md). No
Cubism Core binary is included or needed.

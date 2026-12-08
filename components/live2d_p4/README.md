# live2d_p4

Real-time Live2D (Cubism 3) model renderer for ESP32-P4 with a MIPI-DSI panel.
Plain C, no Cubism Core, no external runtime: parses a pre-baked model, evaluates
parameters and CubismPose, deforms the mesh, rasterises through the PPA and hands
the result to the DSI framebuffer zero-copy.

## Install

```yaml
# idf_component.yml
dependencies:
  live2d_p4:
    git: https://github.com/XxAZVDxX/Live2D_on_ESP32_P4.git
    path: components/live2d_p4
    version: v1.2.0          # a git ref (tag/branch/commit), not semver
```

`version` is optional — without it the default branch is used.

Requires ESP-IDF ≥ 5.5 and target `esp32p4`.

## Use

```c
#include "live2d_p4.h"

l2d_create();                    /* starts the render task */
l2d_switch_to("/sdcard/live2d/haru.l2d",
              "/sdcard/live2d/haru_tex.rgb565", "/sdcard/live2d/haru_tex.alpha",
              NULL, NULL, NULL, NULL, NULL);
```

Frames are pulled, not pushed:

```c
const void *fb = l2d_get_frame_buffer();
if (fb) {
    lvgl_port_lock(0);
    lv_image_set_src(img, fb);          /* or memcpy into your own buffer */
    lvgl_port_unlock();
    l2d_frame_consumed();               /* ack — without it you get tearing */
}
```

Full API: [`include/live2d_p4.h`](include/live2d_p4.h).

## Porting

The component does not know where settings or storage come from. It ships weak
defaults (NVS in namespace `live2d`, SD always "ready") and calls through these
hooks, which you override by defining strong symbols with the same names:

| Hook | Default behaviour |
|---|---|
| `l2d_port_init()` | just `l2d_port_settings_init()` |
| `l2d_port_settings_get_i32/_set_i32/_get_bool/_set_bool/_get_str/_set_str` | NVS in namespace `live2d` |
| `l2d_port_sd_acquire()` / `_release()` | no-op, returns true |
| `l2d_port_sd_ready()` | returns true |

The demo overrides `l2d_port_init()` to mount the SD card and the three
`l2d_port_sd_*` hooks to take a mutex — see
[`demo/live2d_p4_hello/main/sd_card.c`](../../demo/live2d_p4_hello/main/sd_card.c).

Declarations and the weak-symbol contract:
[`include/live2d_p4_port.h`](include/live2d_p4_port.h).

## Model format

Raw files on disc, one set per model:

| File | Contents |
|---|---|
| `*.l2d` | geometry, parts, parameters, physics |
| `*.motion` | baked idle motion / expressions (optional) |
| `*_tex.rgb565` + `*_tex.alpha` | texture page, split RGB565 / alpha |
| `*_tex1.*`, `*_tex2.*` | optional further pages |

Textures must be square and 256 / 512 / 1024 px. To produce these from a normal
Cubism model use
[ESP32_P4_Live2D_Convert_Tools_App](https://github.com/XxAZVDxX/ESP32_P4_Live2D_Convert_Tools_App).

## Licence

**CC BY-NC 4.0** — free for non-commercial use, credit required. Commercial use
needs a separate licence (open an issue). The demo's bundled model is Live2D's
**Haru** sample under the Cubism SDK sample-model terms, which is a different
licence — see the repository [NOTICE.md](../../NOTICE.md). No Cubism Core binary
is included or needed.

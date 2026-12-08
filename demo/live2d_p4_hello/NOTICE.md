# Notices

## Renderer and panel driver

`main/live2d_manager.c`, `main/screen_backlight.c` and `components/esp_lcd_st7102/`
are original code from this project. Use them under the terms of the repository
licence.

The renderer implements the parts of the Live2D Cubism runtime it needs
(parameter evaluation, CubismPose, deform, mask and blend) directly against the
baked `.l2d` format. It does **not** link or redistribute Live2D's Cubism Native
SDK or Cubism Core.

## Bundled model — Live2D "Haru"

`sdcard/live2d/haru.*` is the **Haru** sample model from Live2D Inc.'s Cubism SDK
for Native (`CubismSdkForNative-5-r.5/Samples/TypeScript/Demo/.../Haru`).

It is redistributed here under the Cubism SDK sample-model terms published by
Live2D Inc.:

> These sample models are provided for use with the Cubism SDK, and may be used,
> modified and redistributed for both commercial and non-commercial purposes,
> subject to the Live2D Cubism SDK licence agreements.

See the upstream documents for the authoritative text:

- <https://www.live2d.com/en/sdk/license/>
- <https://www.live2d.com/en/sdk/download/native/>

The files are converted from the original `.moc3` + `.png` layout into the raw
RGB565 + alpha-plane format this renderer reads, plus a sampled `.motion` blob.
No Cubism Core binary is included or required.

If you do not want to be bound by Live2D's sample-model terms, delete
`sdcard/live2d/` and supply your own model.

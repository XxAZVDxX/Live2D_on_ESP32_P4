# Live2D on ESP32-P4

[![Platform](https://img.shields.io/badge/platform-ESP32--P4-blue)](https://www.espressif.com/en/products/socs/esp32-p4)
[![UI](https://img.shields.io/badge/UI-LVGL-orange)](https://lvgl.io/)
[![Screen](https://img.shields.io/badge/display-480%C3%97800%20MIPI-brightgreen)]()
[![Licence](https://img.shields.io/badge/licence-CC%20BY--NC%204.0-lightgrey)](LICENSE)

[English](README.md) | **中文**

在 **ESP32-P4** 上实时渲染 Live2D（Cubism 3）模型的轻量方案，驱动一块
480×800 MIPI-DSI 触摸屏。纯 C 实现：解析预烘焙模型、求值参数与 CubismPose、
变形网格、经 PPA 光栅化，结果直接交给帧缓冲——不用 Cubism Core，没有外部运行时。

---

## 演示视频

| YouTube | Bilibili |
|:---:|:---:|
| [![YouTube](https://img.shields.io/badge/YouTube-观看短视频-red?logo=youtube&logoColor=white)](https://www.youtube.com/shorts/IKaAJqeQ7i8?feature=share) | [![Bilibili](https://img.shields.io/badge/Bilibili-观看演示-fb7299?logo=bilibili&logoColor=white)](https://www.bilibili.com/video/BV1Axgg6aEfV?t=5.9) |

---

## 硬件

- **开发板** —— [yuyinglcd](https://www.yuyinglcd.com/) 的 ESP32-P4-C6 模组：
  16 MB flash、≥16 MB PSRAM
- **屏幕** —— 4.3″ 480×800 触摸屏，MIPI-DSI，来自
  [yuyinglcd](https://yuyinglcd.com/ch/products/1/4/549)
- **存储** —— 一张 microSD 卡，放模型文件

---

## 特性

- 全分辨率 480×800 下约 20 fps；渲染分辨率可降到 240×400 或 120×200
  （由 PPA 放大），用画质换速度
- **零拷贝** —— LVGL 的绘制缓冲**就是** DSI 帧缓冲
- **触摸跟随** —— 模型的头和眼睛跟着手指动
- 动作、眨眼、呼吸、待机动画都烘进了模型里
- 约占 877 KB flash、35 KB 内部 RAM

---

## 组件

渲染器以 ESP-IDF 受管理组件的形式发布：**[`components/live2d_p4`](components/live2d_p4)**
（需要 ESP-IDF ≥ 5.5，目标 `esp32p4`）。在 `idf_component.yml` 里加一段：

```yaml
dependencies:
  live2d_p4:
    git: https://github.com/XxAZVDxX/Live2D_on_ESP32_P4.git
    path: components/live2d_p4
    version: v1.2.0          # 是 git ref，不是 semver 范围
```

然后这样调用：

```c
#include "live2d_p4.h"

l2d_create();
l2d_switch_to("/sdcard/live2d/haru.l2d",
              "/sdcard/live2d/haru_tex.rgb565", "/sdcard/live2d/haru_tex.alpha",
              NULL, NULL, NULL, NULL, NULL);

for (;;) {
    const void *fb = l2d_get_frame_buffer();
    if (fb) {
        present(fb);            // LVGL、DSI 帧缓冲……
        l2d_frame_consumed();   // 把缓冲还给渲染线程
    }
    vTaskDelay(pdMS_TO_TICKS(10));
}
```

设置项和 SD 卡访问走 `live2d_p4_port.h` 里的弱符号钩子：你需要哪个，就在自己
的工程里定义同名强符号，组件会自动用你的实现。

- [组件说明](components/live2d_p4/README.md)
- [`include/live2d_p4.h`](components/live2d_p4/include/live2d_p4.h) —— API
- [`include/live2d_p4_port.h`](components/live2d_p4/include/live2d_p4_port.h) ——
  端口钩子

---

## 示例

**[`demo/live2d_p4_hello`](demo/live2d_p4_hello)** 是一个完整的 PlatformIO
工程，用来消费这个组件——你自己的固件该怎样用它，看这个就够了。同一块
480×800 屏上的动画模型，支持触摸头部与眼睛跟随。

```sh
git clone https://github.com/XxAZVDxX/Live2D_on_ESP32_P4.git
cd Live2D_on_ESP32_P4/demo/live2d_p4_hello
pio run --target upload
```

首次编译会下载 pioarduino 平台、ESP-IDF 和 LVGL，约 1 GB、几分钟。记得先把
`demo/live2d_p4_hello/sdcard/live2d/` 拷到一张 FAT32 卡上，否则开机会只显示
纯色背景。

- [English README](demo/live2d_p4_hello/README.md) · [中文说明](demo/live2d_p4_hello/README.zh.md)
- **转换自己的模型** —— 渲染器要的是 RGB565 平面 + 独立 alpha 通道，不是
  `.moc3` + `.png`。用
  [ESP32_P4_Live2D_Convert_Tools_App](https://github.com/XxAZVDxX/ESP32_P4_Live2D_Convert_Tools_App)

---

## 授权

组件与板级代码采用 **[CC BY-NC 4.0](LICENSE)**。

* 可自由使用、分享、修改，但**仅限非商业用途**。
* **必须署名** —— 写出作者名字，并附上本仓库链接。
* **商业使用需另行授权** —— 请开 issue 联系。

内置模型是 Live2D 官方 **Haru** 示例，仍按 Cubism SDK 示例模型条款分发
（该条款是允许商用的）；`esp_lcd_st7102` 屏幕驱动是乐鑫的代码，采用
Apache-2.0。这两者都不受上面限制约束——详见 [NOTICE.md](NOTICE.md)。
不含也不需要 Cubism Core 二进制。

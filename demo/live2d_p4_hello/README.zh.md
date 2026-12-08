# Live2D on ESP32-P4 — 最小示例

[English](README.md) | **中文**

在 480×800 MIPI-DSI 屏上用 ESP32-P4 以 20 fps 绘制 Live2D（Cubism 3）模型，
占用约 7 % 的 RAM 和 5 % 的 flash。手指触摸屏幕，模型的头部和眼睛会跟随。

本目录是一个完整的 PlatformIO 工程，但**渲染器已不在其中**：它是一个受管理组件
**`live2d_p4`**，由 `main/idf_component.yml` 引入。`main/` 里剩下的全是板级代码，
读懂它就是这个示例的意义——它就是"如何使用该组件"的范例。

```
demo/live2d_p4_hello/
├── platformio.ini            构建配置
├── CMakeLists.txt            工程入口
├── sdkconfig.defaults        必需的 IDF 配置（不要删）
├── partitions.csv
├── NOTICE.md                 授权 + 内置模型条款
├── main/
│   ├── main.c                ← 屏幕、LVGL、触摸、帧泵（约 450 行）
│   ├── sd_card.c/.h          ← 端口覆盖：SD 挂载 + 互斥锁
│   ├── screen_backlight.c/.h
│   ├── st7102_init_cmds.h
│   ├── idf_component.yml     ← live2d_p4 依赖
│   └── live2d/
│       └── l2d_embedded_model.h
├── components/esp_lcd_st7102/  屏幕驱动
├── sdcard/live2d/            把这些拷到 SD 卡
└── tools/                    构建补丁（编译时打入 ESP-IDF）
```

## 依赖写法

```yaml
dependencies:
  live2d_p4:
    git: https://github.com/XxAZVDxX/Live2D_on_ESP32_P4.git
    path: components/live2d_p4
    version: v1.2.0          # 是 git ref，不是 semver 范围
    override_path: "../../../components/live2d_p4"   # 用仓库里的本地副本
```

`override_path` 让构建直接使用本仓库中 `components/live2d_p4/` 的代码，改完立即
生效。删掉这一行就会严格编译已发布的版本。

## 示例必须自己提供什么

组件不碰 SD 卡，也不碰屏幕。它只对"应用侧"有两项需求，出厂是弱符号默认实现，
由 `main/sd_card.c` 覆盖：

| 覆盖的函数 | 示例为什么需要自己实现 |
|---|---|
| `l2d_port_init()` | 挂载 SD 卡到 `/sdcard`（LDO 通道 4，SDMMC slot 0） |
| `l2d_port_sd_acquire()` / `_release()` | 多文件读取模型时加互斥锁 |
| `l2d_port_sd_ready()` | 返回真实挂载状态 |

设置在示例中没有覆盖，用的是组件默认实现（NVS 命名空间 `live2d`）。详见
[`components/live2d_p4/include/live2d_p4_port.h`](../../components/live2d_p4/include/live2d_p4_port.h)。

## 特性

- 从 SD 卡读取预烘焙模型，480×800、20 fps 实时渲染
- 触摸头/眼跟随（ST7123，20 ms 轮询）
- 动作、眨眼、呼吸、待机动画全部烘焙进模型
- 不需要 Cubism Core，不依赖外部运行时

## 硬件

ESP32-P4（16 MB flash，≥16 MB PSRAM），4.0" 480×800 ST7102 MIPI-DSI 板，
加一张 microSD 卡。

| 信号 | GPIO |
|---|---|
| MIPI-DSI | 2 lane，820 Mbps |
| 背光（PWM） | 20 |
| 触摸 I²C SCL / SDA | 8 / 7 |
| SD（SDMMC slot 0） | CLK 43, CMD 44, D0–D3 39–42 |

MIPI-DSI PHY 需要 LDO 通道 3 输出 2500 mV，SD 引脚需要 LDO 通道 4，
这两项分别在 `main.c` 和 `sd_card.c` 中处理。

## 编译

需要 [PlatformIO Core](https://docs.platformio.org/en/latest/core/install.html)
（`pip install platformio`）。首次编译会下载 pioarduino 平台、ESP-IDF 以及 LVGL
相关组件，约 1 GB，需要几分钟。

```sh
pio run                        # 编译
pio run --target upload        # 烧录
pio device monitor             # 串口日志（115200）
```

正常启动日志类似：

```
I (xxx) st7102: Panel initialized
I (xxx) main: ZERO-COPY OK: LVGL draw buffer IS the DSI framebuffer
I (xxx) sd_card: SD card mounted at /sdcard
I (xxx) live2d: model loaded: haru
I (xxx) main: frames=120 model=1 bg=0 res=1 psram free=...
```

`ZERO-COPY OK` 很关键——如果打印的是 `STILL COPYING`，说明 LVGL 自己分配了绘制
缓冲，每帧要多一次 `memcpy`，会丢掉约 30 % 的帧预算，并且能看到撕裂。

## 模型文件

把 `sdcard/live2d/` 拷到 FAT32 卡的 `/sdcard/live2d/`：

```
haru.l2d            160 KB   模型几何 + 部件
haru.motion         570 KB   动作 / 表情数据
haru_tex.rgb565     128 KB   贴图页 0，RGB565
haru_tex.alpha       64 KB   贴图页 0，alpha
haru_tex1.*                  贴图页 1
haru_tex2.*                  贴图页 2
```

没有 SD 卡时示例也能启动，只是显示背景色。

### 转换自己的模型

渲染器需要裸 `RGB565` + 独立 alpha 平面，而不是 Live2D 的 `.moc3` + `.png`。
用转换工具：载入模型、选择页尺寸，直接生成可拷进 `/sdcard/live2d/` 的文件：

> **[XxAZVDxX/ESP32_P4_Live2D_Convert_Tools_App](https://github.com/XxAZVDxX/ESP32_P4_Live2D_Convert_Tools_App.git)**

贴图必须为正方形，尺寸 256 / 512 / 1024 px。然后把 `main.c` 里的
`l2d_switch_to()` 指向你的文件；只有一页贴图时第 1/2 页传 `NULL`。

## 授权

组件与本示例的原创代码采用 **CC BY-NC 4.0**：可免费用于非商业用途，**必须署名**；
商业使用需另行授权。内置 **Haru** 模型是另一种情况——它是 Live2D Inc. 的官方示例，
按 Cubism SDK 示例模型条款分发。`esp_lcd_st7102` 屏幕驱动是乐鑫的代码，采用
Apache-2.0。详见 [NOTICE.md](NOTICE.md)。不含也不需要 Cubism Core 二进制。

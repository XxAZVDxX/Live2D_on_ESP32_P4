# Live2D on ESP32-P4 —— 最小示例

[English](README.md) | **中文**

在 480×800 的 MIPI-DSI 屏幕上，用 ESP32-P4 以 20 fps 绘制一个 Live2D（Cubism 3）
动画模型，只占用约 7% 的 RAM 和约 5% 的 Flash。用手指触摸屏幕，模型的头部和眼睛
会跟随手指移动。

渲染器已经裁剪到只保留本示例用到的功能；所有跟板子相关的代码都在
`main/main.c` 和 `main/shims/` 里。

本目录是一个完整、自包含的 PlatformIO 工程 —— 克隆下来直接 `pio run` 就行。

```
demo/live2d_p4_hello/
├── platformio.ini            编译配置
├── CMakeLists.txt            工程入口
├── sdkconfig.defaults        必需的 IDF 配置（不要删）
├── partitions.csv
├── NOTICE.md                 许可 + 随附模型条款
├── main/
│   ├── main.c                ← 你唯一需要读的文件
│   ├── CMakeLists.txt
│   ├── idf_component.yml
│   ├── live2d_manager.c/.h   渲染器
│   ├── screen_backlight.c/.h
│   ├── st7102_init_cmds.h
│   ├── live2d/
│   │   └── l2d_embedded_model.h
│   └── shims/                ← 渲染器需要的 11 个符号
│       ├── shims.c
│       ├── settings.h        NVS 键值对
│       ├── storage.h         SD 卡
│       └── bg_data.h         只有 `hiyori_bg_names`
├── components/esp_lcd_st7102/  屏幕驱动
├── sdcard/live2d/            把这些文件拷到 SD 卡上
└── tools/                    编译补丁 + 模型转换工具
```

## 功能

- 从 SD 卡渲染预先烘焙好的 Live2D 模型，480×800，20 fps
- 触摸头/眼追踪（ST7123，20 ms 轮询）
- 动作、眨眼、呼吸、待机动画，全部已经烘焙进模型文件
- 不需要 Cubism Core，也没有外部运行时 —— 渲染器就是本仓库里的 C 代码


## 硬件

ESP32-P4（16 MB Flash，≥16 MB PSRAM）+ 4.0 寸 480×800 ST7102 MIPI-DSI 屏，
再加一张 microSD 卡。

| 信号 | GPIO |
|---|---|
| MIPI-DSI | 2 条 lane，820 Mbps |
| 背光（PWM） | 20 |
| 触摸 I²C SCL / SDA | 8 / 7 |
| SD（SDMMC 槽 0） | CLK 43，CMD 44，D0–D3 39–42 |

MIPI-DSI 的 PHY 需要先打开 LDO 通道 3（2500 mV），SD 焊盘需要 LDO 通道 4。
这两点在 `main.c` 和 `shims.c` 里都已经处理好了。

## 编译

需要 [PlatformIO Core](https://docs.platformio.org/en/latest/core/install.html)
（`pip install platformio`）。首次编译会下载 pioarduino 平台、ESP-IDF 和 LVGL
组件 —— 大概 1 GB，耗时几分钟。

```sh
pio run                        # 编译
pio run --target upload        # 烧写
pio device monitor             # 看日志（115200）
```

启动正常的话，日志应该长这样：

```
I (xxx) st7102: Panel initialized
I (xxx) main: ZERO-COPY OK: LVGL draw buffer IS the DSI framebuffer
I (xxx) shims: SD card mounted at /sdcard
I (xxx) main: model loaded: haru
I (xxx) main: frames=120 model=1 bg=0 res=1 psram free=...
```

`ZERO-COPY OK` 这一行很关键。如果打印的是 `STILL COPYING`，说明 LVGL 自己分配了
绘制缓冲 —— 你会因为一次 `memcpy` 损失约 30% 的帧预算，并且看到撕裂。

## 模型文件

把 `sdcard/live2d/` 拷到 FAT32 卡的 `/sdcard/live2d/` 目录：

```
haru.l2d            160 KB   模型几何 + 部件
haru.motion         570 KB   动作 / 表情数据
haru_tex.rgb565     128 KB   贴图第 0 页，RGB565
haru_tex.alpha       64 KB   贴图第 0 页，alpha
haru_tex1.*                  第 1 页
haru_tex2.*                  第 2 页
```

没有 SD 卡也没关系：示例照样能启动，只是显示背景色。

### 转换你自己的模型

本渲染器需要裸的 `RGB565` + 独立 alpha 平面，不是 Live2D 的 `.moc3` + `.png`
结构。用转换工具 App：载入模型、选好贴图页尺寸，它就会输出可直接放进
`/sdcard/live2d/` 的文件：

> **[XxAZVDxX/ESP32_P4_Live2D_Convert_Tools_App](https://github.com/XxAZVDxX/ESP32_P4_Live2D_Convert_Tools_App.git)**

或者用示例附带的命令行版本：

```sh
./tools/make_live2d_folder.command <你的模型目录> 512 <名字>
```

贴图必须是正方形，256 / 512 / 1024 像素。然后改 `main.c` 里的 `MODEL_*` 路径；
只有一张贴图页时把第 1/2 页留成 `""`。

## 许可

渲染器和屏幕驱动是本项目自有代码。随附模型是 Live2D 的 **Haru** 示例，按 Cubism
SDK 示例模型条款再分发，详见 [NOTICE.md](NOTICE.md)。本示例**不包含** Cubism
**Core**，也不需要它。

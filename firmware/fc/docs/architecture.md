# 架构与实现

固件按 60 Hz NTSC 节奏运行 Nofrendo。ESP32-S3 的两个核心分别承担模拟和外围数据流。菜单、游戏、暂停及存档共用同一套输入与显示设备。

```mermaid
flowchart LR
    HID["USB HID 键盘"] --> UI["游戏库、帮助和暂停"]
    HID --> Core["Core 1 · Nofrendo"]
    ROM["Flash ROM 库"] --> Core
    UI --> Core
    Core <--> Save["卡带存档与即时存档 NVS"]
    Core --> Frames["帧槽 · Core 0 显示任务"]
    Frames --> LCD["SPI DMA · ST7789"]
    UI --> LCD
    Core --> Audio["Core 0 · PCM 队列和 I²S"]
    Audio --> Codec["ES8388 · 耳机和扬声器"]
```

| 路径或任务 | 职责 |
| --- | --- |
| [`main.c`](../main/main.c)、[`menu.c`](../main/menu.c) | 启动外围与存储，处理 USB 按键和 UART 命令，绘制游戏库、帮助和暂停页 |
| [`keyboard.c`](../main/keyboard.c) | 运行 USB Host 与 HID 任务，把 Boot 键盘报告转换成手柄状态与菜单按键事件 |
| [`fc_game.c`](../main/fc_game.c)、[`fc_game_core.c`](../main/fc_game_core.c) | Core 1 的 `fc_game` 负责帧调度、Nofrendo 生命周期、输入采样和 APU 输出 |
| [`display.c`](../main/display.c) | Core 0 的 `fc_lcd` 消费画面，使用 SPI2 和 DMA 写入 ST7789 |
| [`headphones.c`](../main/headphones.c)、[`board_io.c`](../main/board_io.c) | Core 0 的 `fc_phone` 消费 PCM，驱动 I²S、ES8388 和 XL9555 功放控制 |
| [`fc_roms.c`](../main/fc_roms.c)、[`fc_saves.c`](../main/fc_saves.c)、[`fc_state.c`](../main/fc_state.c) | 解释 ROM 索引，处理卡带 RAM 和即时快照 |

## 从键盘到模拟帧

HID 报告提供持续按键和按下边沿。模拟线程在每帧采样持续状态，菜单线程消费边沿。键盘断开时清除输入，按 Enter 启动游戏后等其松开，恢复游戏时屏蔽当下仍按着的手柄键，避免菜单按键传入游戏。

周期 `esp_timer` 唤醒模拟任务。任务一次最多补三帧，补帧期间每帧都推进模拟并产出音频，只请求绘制该批最后一帧。暂停请求在帧边界处理，停止计时、回收待传输画面并清空音频队列，再显示冻结帧上的菜单。加载即时存档后仍暂停。退出释放当前模拟会话和相关缓冲。

游戏任务栈在片内 RAM，以支持 Flash 读写路径。所选 ROM 载入 PSRAM 并校验，模拟器会话使用 576 KiB PSRAM 内存池。2 KiB CPU 工作 RAM 优先放在片内。LCD 使用片内 DMA 条带缓冲。MMC5/VRC7 的 PPU 帧缓冲也会尝试使用片内 RAM。

## 显示管线

PPU 生成 256×240 索引色画面，横向按 5:4 最近邻扩展到 320×240，保留全部 240 行。普通 Mapper 在模拟线程生成 RGB565 帧。MMC5/VRC7 将索引和调色板留在帧槽，由显示线程准备 DMA 条带时展开。三个帧槽在生产与消费之间交接，新的帧可替换还没被显示线程取走的旧帧，避免积压增加操作延迟。

SPI 配置为 80 MHz。整帧为 153,600 字节，按位速率计算，纯像素数据的传输下限是 15.36 ms。实际交替准备并发送 16、32、48、48、48、48 行。背光保持恒亮，软件按五档调色，避免此前背光软件 PWM 与 I²C 音量操作相互影响。

串口报告区分模拟、请求绘制与 LCD 写入完成帧率。长帧间隔、队列替换与传输出错各有计数。SPI 完成率衡量数据送达 LCD 的速度，面板扫描同步和撕裂需要实屏评估。[LCD 刷新实验](../../selftest/video-analysis.md)

## 音频管线

每模拟帧生成 400 个单声道样本，采样率 24 kHz。音频任务将样本写入 16 位双声道 I²S。耳机接 ES8388 的 LOUT1/ROUT1，板载功放接 LOUT2/ROUT2，由 XL9555 P0.2 低电平使能。两路共享数字音频，在编解码器模拟输出处独立调音量，扬声器默认静音。固件采用手动切换。

F8 经游戏 PCM 队列输出诊断双音，同时回读 DAC 寄存器并测量 ESP32 端时钟。F9 重启 I²S，直接写入 800 Hz 和 1200 Hz 双音，必要时比较麦克风采到的幅度。串口写入和引脚计数覆盖数字链路，耳机与扬声器是否出声由实听确认。

## Mapper 扩展

Mapper 0、2、3、4 复用 Nofrendo 核心。MMC5 由 [`fc_mmc5.c`](../main/fc_mmc5.c) 接入 PRG/CHR 分库、ExRAM 扩展属性、扫描线 IRQ 和上游扩展音频，CMake 注入 PPU 绘制钩子。MMC5 垂直分屏未实现。

VRC7 由 [`fc_vrc7.c`](../main/fc_vrc7.c) 实现分库、1 KiB CHR-RAM 页、IRQ 与寄存器写入时序。FM 调用所附 emu2413 的 VRC7 音色，以原生步进计算，再整数降采样并混入 APU 输出。两类扩展目前只接受已实现的卡带布局，覆盖范围见[存储设计](storage.md)。

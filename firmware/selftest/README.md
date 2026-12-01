# 自检固件

适用于正点原子 ATK-DNESP32S3 开发板和配套 2.4 寸 ATK-MD0240（ST7789，320×240）。固件提供八页中文自检，包括板载外设、Wi‑Fi 与 BLE 扫描、三台网络收音机，以及固定 24 FPS 的全屏刷屏对照。使用 ESP-IDF v5.5.2 构建。

- [硬件引脚、跳线和双 USB 口](../../docs/hardware.md)
- [开发与上板实测](validation.md)
- [LCD 速度与撕裂实验](video-analysis.md)
- [第三方组件与资产许可](../../THIRD_PARTY_NOTICES.md)

## 自检页面

1. 液晶显示「基础自检」后，依次按下并松开 `KEY0`、`KEY1`、`KEY2`、`KEY3`、`BOOT`。每行会显示「按下」或「松开」。`BOOT` 在程序启动后再按，避免在复位时进入下载模式。
2. 按 `KEY0`，应听到一声约 180 ms 的蜂鸣。按 `KEY1`，应听到扬声器依次播放一低一高两个短音。每次按下只触发一次，等当前测试结束后再触发下一次。
3. 按住 `KEY2`，板载红色 `LED` 应点亮，松开即熄灭。屏幕上的红灯行会同步切换。蓝色 `PWR` 是电源灯。
4. 音频行的「已发送」表示程序已发出蜂鸣或播放信号，实际出声需听辨。「故障」表示检测到通信或驱动错误，串口监视器有错误详情。

`RESET` 接模组 `EN`，按下会重启自检程序。它不参与屏幕上的按键状态显示。

长按 `KEY3` 约 0.7 秒切到下一页。每次换页后松手，下次长按再切换。`KEY2` 在各页仍同步控制红灯。收音机页和视频页有专用按键行为，见下表。蓝色 `PWR`、电源开关和 `RESET` 通过肉眼观察上电与重启检查。

| 页面 | 操作与预期 |
| --- | --- |
| 基础自检 | 按键、红灯、蜂鸣器、扬声器。插入 `PHONE` 耳机后也可按 `KEY1` 听相同双音。 |
| 传感器原始读数 | 遮住或照亮 `AP3216C`，观察环境光、接近和红外强度。转动板子观察 `QMA6100P` 的 `X/Y/Z`，对着板载麦克风说话观察峰值。EEPROM 只读检查验证 AT24C02 响应。 |
| 红外与存储 | 用 NEC 红外遥控器对准板载接收头，接收帧数应增加。发射测试把 `P3` 短接在 **2–3**，按 `KEY2` 发送 38 kHz 测试脉冲。此页还显示 Flash 物理容量和 PSRAM 4 KiB 读写结果。 |
| 附件与扩展接口 | 有 TF 卡时按 `KEY2` 读第 0 扇区。读卡时暂停共用 `GPIO2` 的红外接收。`P3` 短接 **1–2** 后旋转 `RV1`，看 ADC 原始值变化。装有 `OV2640` 或 `OV5640` 时，启动后在本页按 `BOOT` 测 SCCB 芯片 ID。 |
| 外接温湿度 | 关电后装上 `DHT11` 或 `DS18B20`，在 `P5` 短接 **3–5**，保留 SPI LCD 的 **4–6** 跳线。启动后按 `KEY2` 读取温度，DHT11 还显示湿度。`GPIO0` 与 `BOOT` 共用，测量期间松开 `BOOT`，保持 `P5` 的 1–3 断开。 |
| 无线扫描 | 按 `KEY2`，先扫描 2.4 GHz Wi‑Fi，再接收约 5 秒 BLE 广播。两个列表各显示最强 5 条，含 RSSI（dBm）、名称和 Wi‑Fi 信道。隐藏 Wi‑Fi 显示地址尾号，匿名 BLE 显示广播地址。BLE 按地址计数，超过 96 个显示 `96+`。 |
| 网络收音机 | 已配网时，开机连接本机配置的 Wi‑Fi 并默认播放经济之声。短按 `BOOT` 依次切到中国之声、音乐之声，再回到经济之声，屏幕显示当前台名。`KEY0` 减音量、`KEY1` 加音量，每次 10 个百分点。`KEY2` 停止或重新播放，长按 `KEY3` 进入视频测试页。 |
| 视频刷新测试 | 从收音机页长按 `KEY3` 进入。按 `KEY2`，用同一段 320×240、90 帧 MJPEG 对比 40 MHz 与 80 MHz SPI，两轮均固定 24 FPS，开播前会显示 SPI 时钟。结束后显示平均 FPS、解码耗时、整帧刷屏耗时、帧间 P95 和首帧耗时。播放中再按 `KEY2` 停止。 |

视频测试使用全屏更新，两轮均按约 41.67 ms 的节奏送帧，每轮保留完整的 90 帧。JPEG 解码与 SPI 发送在两个核心上并行，使用两块 PSRAM 帧缓冲。SPI 在每帧内连续传输，两个 DMA 缓冲轮换。首帧从每轮 SPI 配置就绪算到第一帧发送完成。移动竖线用来对比两种 SPI 时钟下的撕裂和拖影。测试结束后屏幕恢复到 20 MHz。也可用右侧 USB 串口发送一行 `video` 来启动测试。测试片内置在固件，通过 `python tools/build_video.py` 重新生成，需要 Pillow。

无线扫描仅接收广播，不连接或配对，设备名和地址只显示在本机屏幕上。字库覆盖 ASCII 和常用中文，超宽名称按行裁切，字库中没有的字符显示替代符号。扫描结果用于验证 2.4 GHz Wi‑Fi 和 BLE 的接收能力。

RGB LCD、ATK 串口模块、扩展 I/O、5 V / 3.3 V 排针是扩展接口。自检屏幕使用配套 SPI LCD。摄像头项目验证控制总线和芯片 ID，摄像头图像、扩展模块以及各供电脚电压需要对应的设备或仪表验证。

## 构建与烧录

将 LCD 插入 `SPI LCD` 接口，`P5` 短接 **4–6**。在 ESP-IDF v5.5.2 终端进入仓库的 `firmware/selftest/` 目录。Windows 建议把仓库放在纯 ASCII 路径。第一次构建会从 ESP Component Registry 下载锁定版本的组件。以下命令均在该固件目录下运行。

```powershell
idf.py build
idf.py -p COM16 flash monitor
```

`COM16` 是测试机上右侧 USB 口的示例，换成自己的端口。首次安装使用 `flash` 写入 bootloader、分区表和应用。该操作会替换设备原有固件和分区表。单独更新应用时，用 `python ../tools/flash_partition.py --port COM16 factory build/ATK-DNESP32S3.bin` 检查设备分区表后写入。串口波特率为 115200。

### 可选配网

未配网时开机进入基础自检。首次完整烧录后关闭串口监视器，再运行以下命令并按提示输入自己的 2.4 GHz Wi‑Fi 和 WPA/WPA2 密码。

```powershell
python tools/provision_wifi.py --port COM16
```

凭据存放在独立的 `radio_wifi` NVS 分区，脚本只写该分区。此分区未加密，固件包和仓库应排除其镜像与整片 Flash 备份。按 `RESET` 后可验证自动播放。电台使用央广 HTTP HLS 直播，播放依赖互联网和源站可用性。

## 中文字库

`main/font16.bin` 是 GNU Unifont 16.0.04 的位图子集，原始字形由 Unifont 贡献者提供，按 SIL Open Font License 1.1 分发。修改界面文字后可用 `python tools/build_font.py unifont-16.0.04.hex.gz` 重新生成。[字库来源](https://unifoundry.com/pub/unifont/unifont-16.0.04/font-builds/)

## 硬件资料

- [正点原子开发板资料页](https://www.openedv.com/docs/boards/esp32/ATK-DNESP32S3.html)
- [官方 V1.2 原理图](https://github.com/openedv/ATK-DNESP32S3-Board/blob/master/1_docs/1_sch/ATK_DNESP32S3%20V1.2.pdf)
- [官方 SPI LCD 例程](https://github.com/openedv/ATK-DNESP32S3-Board/tree/master/2_examples/1_ESP_IDF/1_basic_routines/12_spilcd)
- [官方 ES8388 音乐播放例程](https://github.com/openedv/ATK-DNESP32S3-Board/tree/master/2_examples/1_ESP_IDF/1_basic_routines/30_music)

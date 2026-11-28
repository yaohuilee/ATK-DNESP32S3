# 硬件与接口

测试组合为正点原子 ATK-DNESP32S3 和 ATK-MD0240 2.4 寸 ST7789 模块。屏幕横置使用 320×240 RGB565，插在 SPI LCD 接口，P5 短接 4–6。以下引脚按开发板 V1.2 原理图和固件实际用法整理。

| 功能 | 信号与连接 |
| --- | --- |
| SPI LCD | SPI2，SCLK GPIO12，MOSI GPIO11，CS GPIO21，D/C GPIO40。复位走 XL9555 P1.2，背光走 P1.3。LCD 刷屏只写，SPI 总线上另有共享给 TF 的 MISO GPIO13。 |
| 板载 I²C | SDA GPIO41，SCL GPIO42。7 位地址为 XL9555 `0x20`、ES8388 `0x10`、AP3216C `0x1E`、QMA6100P `0x12`、AT24C02 `0x50`。 |
| KEY0 / KEY1 / KEY2 / KEY3 | 分别为 XL9555 P1.7 / P1.6 / P1.5 / P1.4，按下为低电平。 |
| BOOT / RESET | BOOT 为 GPIO0，低电平有效，复位期间参与启动模式选择。RESET 接 EN。 |
| 红色 LED / 蓝色 PWR | 红色 LED 走 GPIO1，低电平点亮。蓝色 PWR 是电源指示灯。 |
| 蜂鸣器 | XL9555 P0.3，低电平开启。 |
| 扬声器、耳机、板载麦克风 | I²S MCLK GPIO3、BCLK GPIO46、LRCK GPIO9、ESP 输出 GPIO10、ESP 输入 GPIO14。扬声器经 ES8388 和 MD8002A，功放由 XL9555 P0.2 低电平使能。 |
| 红外 | AP3216C 提供光照、接近和红外强度读数。遥控器另用独立红外接收头 GPIO2。测试发射走 GPIO8，P3 短接 2–3。 |
| TF 卡 / RV1 | TF 共享 SPI2，片选 GPIO2，读卡时固件临时暂停红外接收。电位器 RV1 经 P3 的 1–2 档接到 GPIO8 / ADC1_CH7。 |
| DHT11 / DS18B20 | 外接传感器接 GPIO0，P5 短接 3–5、断开 1–3，LCD 的 4–6 保持短接。读数时松开 BOOT。DHT11 提供温湿度，DS18B20 提供温度。 |
| 摄像头 | OV2640 / OV5640 配件。自检只检查芯片 ID，SCCB SDA GPIO39、SCL GPIO38，PWDN / RESET 走 XL9555 P0.4 / P0.5。 |

改跳线或插拔传感器前关电。RGB LCD、ATK 串口模块、扩展 I/O 与 5 V / 3.3 V 排针可接相应附件，当前固件的显示输出接 SPI LCD。

## 两个 USB Type‑C

| 在测试板上的位置 | 电路和用途 |
| --- | --- |
| 左 | CH340C USB 转串口，接 ESP32-S3 UART0（GPIO43 TX / GPIO44 RX），可打印 UART 日志，也可在芯片允许 ROM 下载时烧录。 |
| 右 | ESP32-S3 原生 USB（GPIO19 D− / GPIO20 D+）。本固件经 USB Serial/JTAG 输出日志，并在此端口接收 `video` 命令。实测用该口烧录，Windows 枚举为 `COM16`。 |

如果应用导致 USB 串口无法正常使用，可尝试按住 BOOT、按一下 RESET，再松开 BOOT，让芯片进入 ROM 下载模式。CH340C 能独立于应用枚举，但烧录仍依赖 ESP32-S3 的 ROM 下载功能。永久禁用 ROM 下载的 eFuse 一旦烧写，USB 转串口也无法恢复该下载能力。测试过程未修改 eFuse。

参考 [正点原子资料页](https://www.openedv.com/docs/boards/esp32/ATK-DNESP32S3.html)、[ATK-DNESP32S3 V1.2 原理图](https://github.com/openedv/ATK-DNESP32S3-Board/blob/master/1_docs/1_sch/ATK_DNESP32S3%20V1.2.pdf) 和 [Espressif USB Serial/JTAG 文档](https://docs.espressif.com/projects/esp-idf/en/stable/esp32s3/api-guides/usb-serial-jtag-console.html)。

实测的端口识别、烧录顺序和关于“CH340 能否防变砖”的判断见[开发与上板实测](../firmware/selftest/validation.md#一型号确认双-usb-与烧录)。

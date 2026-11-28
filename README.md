# ATK-DNESP32S3

正点原子 ATK-DNESP32S3 开发板的固件和硬件资料。当前收录配套 ATK-MD0240 2.4 寸 SPI LCD 的自检固件。

| 路径 | 用途 |
| --- | --- |
| [`docs/`](docs/hardware.md) | 开发板引脚、跳线、两个 USB 口和官方资料入口。 |
| [`firmware/selftest/`](firmware/selftest/README.md) | 独立的 ESP-IDF 工程，包含板载外设自检、Wi‑Fi 和 BLE 扫描、网络收音机及 LCD 刷屏测试。 |
| [开发与上板实测](firmware/selftest/validation.md) | 从首次烧录、板载外设和无线扫描到三台收音机的测试过程、结果与证据。 |
| [LCD 速度与撕裂实验](firmware/selftest/video-analysis.md) | 五轮优化、一次 DMA 失败、两次目测对照、原始指标和复测步骤。 |
| [串口证据节选](firmware/selftest/evidence/serial-excerpts.txt) | 板载外设、两轮无线扫描、收音机和各阶段视频测试的串口原文。 |

每个固件在 `firmware/` 下使用独立的项目目录，源码、构建配置、资源和专属文档放在各自项目内。通用硬件资料集中在仓库根目录的 `docs/`。

在 ESP-IDF v5.5.2 终端从仓库根目录构建现有自检固件。

```sh
cd firmware/selftest
idf.py build
```

应用镜像生成在 `firmware/selftest/build/ATK-DNESP32S3.bin`。连接开发板前，参阅[自检固件的烧录与配网说明](firmware/selftest/README.md#构建与烧录)。

[项目许可](LICENSE) · [第三方组件与资产](THIRD_PARTY_NOTICES.md)

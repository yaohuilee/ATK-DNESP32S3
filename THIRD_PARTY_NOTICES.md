# 第三方组件与资产

| 内容 | 来源与许可 |
| --- | --- |
| ESP-IDF v5.5.2 | 构建工具和运行时 SDK。由使用者安装，适用上游各文件的许可。见 [ESP-IDF v5.5.2](https://github.com/espressif/esp-idf/tree/v5.5.2)。 |
| Espressif `esp_audio_codec` 2.5.0 | 构建时从组件注册中心下载。适用 Espressif Modified MIT License，其许可使用范围限 Espressif 产品。见 [锁定版本](https://components.espressif.com/components/espressif/esp_audio_codec/versions/2.5.0)。 |
| Espressif `esp_new_jpeg` 1.0.2 | 构建时从组件注册中心下载。适用 Espressif MIT License，其许可使用范围限 Espressif 产品。见 [锁定版本](https://components.espressif.com/components/espressif/esp_new_jpeg/versions/1.0.2)。 |
| `firmware/selftest/main/font16.bin` | GNU Unifont 16.0.04 的位图子集，按 SIL OFL 1.1 分发。见 [字库许可](firmware/selftest/FONT-LICENSE.txt) 和 [原始字形](https://unifoundry.com/pub/unifont/unifont-16.0.04/font-builds/)。 |
| `firmware/selftest/main/motion_mjpeg.bin` | 项目脚本生成的色条、网格、移动线条和几何图形，帧号由 Pillow 内置字体渲染。Pillow 用于重新生成测试片，固件构建直接读取现有资产。见 [Pillow 许可](https://github.com/python-pillow/Pillow/blob/main/LICENSE)。 |
| 正点原子原理图与例程 | 以链接提供硬件参考，由上游分发。见 [官方仓库](https://github.com/openedv/ATK-DNESP32S3-Board)。 |
| 央广网络直播 | 固件在运行时请求直播流，仓库只含直播地址及播放逻辑。 |
| Nofrendo | FC 构建使用固定检出 [`985c399`](https://github.com/esp-cpp/nofrendo/tree/985c399229712b6a0bb7ffa64d7a658c95de7fd6)，上游核心源码头标注 GNU Library General Public License v2。构建时生成的 PPU 和 APU 改动见 [`firmware/fc/main/`](firmware/fc/main/)。 |
| Espressif `usb_host_hid` 1.2.1 | FC 的 USB 键盘组件，按 [FC 锁文件](firmware/fc/dependencies.lock)从注册中心解析。组件随附 Apache License 2.0。 |
| emu2413 1.5.9 | FC 的 VRC7 合成器，随源码保留 [MIT 许可证](firmware/fc/third_party/emu2413/LICENSE)。上游固定版本为 [`a2dfc20`](https://github.com/digital-sound-antiques/emu2413/tree/a2dfc20ff507e4fd075cd325620bcea655e2c1f7)。 |

项目自行编写的固件和工具采用 [MIT 许可](LICENSE)。字库和外部依赖沿用各自许可。仓库提供项目源码、构建配置、可再生测试资产和文档。

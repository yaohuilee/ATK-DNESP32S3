# 构建、游戏库与烧录

使用 ESP-IDF **5.5.2** 的环境，工作目录为仓库内 `firmware/fc`。项目面向 ESP32-S3，默认配置使用 16 MiB Flash、8 MiB 八线 PSRAM 和 240 MHz CPU。左侧 CH340 用于烧录与监视，右侧原生 USB 接有线 Boot HID 键盘。以下命令中的 `COM3` 是实测端口。

## 从源码构建

```sh
git clone https://github.com/esp-cpp/nofrendo.git .local/nes-core-size
git -C .local/nes-core-size checkout --detach 985c399229712b6a0bb7ffa64d7a658c95de7fd6
idf.py -DFC_TEST_GAMES=ON build
```

已有上游检出时可用 `-DFC_ASSETS=目录` 指向 `nes-core-size` 的父目录。CMake 从固定检出生成带 MMC5 钩子的 PPU 和支持快照的 APU 源文件，构建过程会校验预期的上游代码片段。USB HID 组件由 ESP-IDF 组件管理器按锁文件解析。

产物为 `build/ATK-DNESP32S3-FC.bin`。仅检查键盘时可另用 `idf.py -B build/keyboard -DFC_TEST_GAMES=OFF build`，该构建只输出 USB/内存诊断串口日志。

## 准备和更新游戏库

仓库可生成原创 Mapper 0 诊断卡带，启动后预期显示蓝色背景。

```sh
python tools/build_smoke_rom.py
python tools/pack_roms.py smoke=.local/smoke.nes --output build/smoke-roms.bin
```

使用自行准备的 iNES 文件时，每个条目写成 `ID=文件`。一次打包应列出要保留的所有游戏。ID 最长 31 字符，使用 ASCII 字母、数字、连字符和下划线。部分测试 ID 有内置中文名，其余显示 ID。

```sh
python tools/pack_roms.py game1=.local/game1.nes game2=.local/game2.nes
```

打包器检查头魔数、容量和 ID。Mapper 支持及长度由固件在查库时判断，进入游戏时再核对整份 ROM 的 CRC。格式和兼容规则见[存储设计](storage.md)。

## 首次安装与应用更新

首次安装或主动切换分区布局时运行 `idf.py -p COM3 flash`，写入引导程序、分区表和应用。切换前核对当前布局与需要保留的数据。FC 和板卡自检使用不同布局，自检配网地址落在 FC 游戏库的地址范围内。

已经使用 FC 分区表时，用分区校验工具写单个分区。以下应用与游戏库命令按实际更新需要分别执行。

```sh
python ../tools/flash_partition.py --port COM3 factory build/ATK-DNESP32S3-FC.bin
python ../tools/flash_partition.py --port COM3 fc_roms build/fc_roms.bin
idf.py -p COM3 monitor
```

工具会读取板上分区表并与当前构建结果逐字节核对，再检查镜像是否放得下。添加 `--check` 可只核对。刷应用或游戏库时各自只写目标分区。把 `build/fc_roms.bin` 换成 `build/smoke-roms.bin` 会让当前游戏库只显示诊断卡带，建议用于测试板。

## 快速验收

1. 串口以 115200 波特率观察启动。出现 `Keyboard ready (USB boot HID)` 后，按住右方向再按 Z，预期依次记录 `0x080 → 0x081 → 0x080 → 0x000`。
2. 游戏库应显示可用条目。选择 `smoke`，或发送 `run smoke`，检查 ROM CRC、背景和 `Esc` 暂停、恢复、退出。诊断 ROM 已通过生成和打包验证，其画面仍待实板目测。
3. 用自备游戏验证有声场景、显示与存档。F7 控制板载功放，F8 使用游戏音频通路播放测试音。F9 提供独立直写对照。听感与测试指标的判读见[上板记录](validation.md)。

在仓库根目录运行宿主分区保护测试。

```sh
python -m unittest discover -s firmware/tools -v
```

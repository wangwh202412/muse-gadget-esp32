# Waveshare ESP32-S3-Touch-AMOLED-2.16 — Lichuang 功能增强版

`waveshare-s3-216-lichuang`（`tools/muse/board.sh` 别名 `s3-216-lc`）是在上游
`waveshare-s3-216` 硬件 profile 之上叠加立创 Szpi 软件特性的变体 profile。

## 继承关系

`sdkconfig.defaults` → `devices/sdkconfig.muse` → `devices/sdkconfig.muse-waveshare-s3-216`
→ `devices/sdkconfig.muse-waveshare-s3-216-lichuang`。

- 硬件、型号 ID/名称、板级实现、引脚、电源/轻睡眠配置全部沿用 2.16 原生 profile，
  不在本文件重复，也不改 `board_waveshare_s3_216.c`。
- 本文件只打开共享层（`components/muse`）的立创功能开关。

## 已加入（第一阶段）

| 功能 | 配置 |
|---|---|
| 离线中文 TTS `xiaole` | `CONFIG_MUSE_TTS_LOCAL=y` + `voice_data` 分区 |
| 可选 Volcano TTS | 共用 Settings 与 NVS Key 存储，无需新增 Kconfig |
| 中文 CJK 字幕字体 | `CONFIG_MUSE_CJK_FONT=y`、`CONFIG_MUSE_CJK_FONT_NOTO=y` |
| 实时语音（实验） | `CONFIG_MUSE_REALTIME_VOICE=y` |
| Home 时钟/天气 | `CONFIG_MUSE_HOME_PAGE=y`（上海，Open-Meteo 无 Key） |
| Komari 服务器页 | `CONFIG_MUSE_KOMARI_PAGE=y`（URL 仅存 NVS，profile 留空） |
| Xiaozhi 页 | `CONFIG_MUSE_XIAOZHI_PAGE=y` |
| 内部 RAM 优化 | TLS/任务栈/静态缓冲放 PSRAM，`SPIRAM_MALLOC_ALWAYSINTERNAL=4096` |

## 分区

文件：`partitions_muse_waveshare_s3_216_lc.csv`（16 MiB）

| 分区 | 偏移 | 大小 | 用途 |
|---|---:|---:|---|
| `nvs` | `0x11000` | 48 KiB | 配对、Wi-Fi、Settings、Volcano Key |
| `otadata` | `0x1D000` | 8 KiB | 启动选择 |
| `phy_init` | `0x1F000` | 4 KiB | 射频初始化 |
| `ota_0` | `0x20000` | 4 MiB | App 槽 0 |
| `ota_1` | `0x420000` | 4 MiB | App 槽 1 |
| `prod_data` / `prod_bak` | `0x820000` / `0x821000` | 各 4 KiB | 产品参数 |
| `voice_data` | `0x822000` | 3 MiB | ESP-SR `xiaole` 语料（FAT） |
| `apps` | `0xB22000` | 2 MiB | LittleFS（WASM 应用） |
| `files` | `0xD22000` | 2 MiB | LittleFS（设备文件） |

- 保留双 OTA 与回滚；`nvs`/`otadata`/`phy_init` 位置与 2.16 原 profile 相同。
- `apps`/`files` 只在 WASM 构建使用，本 profile 未开启，故缩小以腾出 `voice_data`。
- `MUSE_TTS_LOCAL` 构建时由 CMake 把 `espressif__esp-sr` 的
  `esp_tts_voice_data_xiaole.dat` 自动写入 `voice_data` 分区，不擦除 NVS。

## 按键与电源

- 从正面看顶部左到右：BOOT（辅助键）、PWR（PMU 电源键）、KEY3（按住说话，松开发送）。
- KEY3 是唯一的软件语音键。PWR 不再映射为语音输入；长按关机由 AXP2101 硬件负责，关机后按住 PWR 依 PMU 设定重新开机。
- 也可在屏幕菜单中选择 Power off。短按 BOOT 为辅助键，不负责开关机。

## 尚未加入

- **TF 卡**：2.16 为 SPI TF（CMD 1 / CLK 2 / D0 3 / CS 41），需把 `muse_tf.c`
  与 `lichuang_sd.c` 解耦并新增 SDSPI 后端，见第二阶段。
- 相机（2.16 无此硬件）、IMU/RTC（暂不需要）。

## 构建与刷机

```sh
source "$HOME/esp/esp-idf-v6.0.3/export.sh"
cd esp32
tools/muse/board.sh build s3-216-lc
tools/muse/board.sh flash s3-216-lc [PORT]
```

产物：`build-muse-waveshare-s3-216-lichuang/muse-gadget.bin`

刷机前用 `MUSE_SKIP_COMPONENT_CLEAN=1 tools/muse/board.sh build s3-216-lc` 重新构建一次：
默认构建结束时 `board.sh` 会删掉 `managed_components/`，而 `flash_args` 里
`voice_data` 的语料文件正是指向其中；保留后才能用 `tools/muse/board.sh flash s3-216-lc`
一次写入 App 与 `xiaole` 声库。也可以改用 `idf.py -B build-muse-waveshare-s3-216-lichuang -p PORT flash`。

> 首次刷机前先按 `waveshare-s3-216.md` 备份整片 16 MiB Flash。不要 `erase-flash`。
> 本 profile 使用自定义分区表，切换自原 `s3-216`（`partitions_muse.csv`）时
> `apps`/`files` 位置变化，属预期；NVS 位置不变。

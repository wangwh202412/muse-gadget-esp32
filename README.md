# ESP32-S3 Muse Gadget（立创·实战派 & 微雪 2.16）

[![Release](https://img.shields.io/github/v/release/wangwh202412/muse-gadget-esp32?display_name=tag&sort=semver)](https://github.com/wangwh202412/muse-gadget-esp32/releases/latest)

面向 ESP32-S3 开发板的 [Muse Gadget SDK](https://github.com/facebookincubator/muse-gadget-sdk) 社区移植与功能扩展仓库，包含两个开发板分支：

| 分支 | 开发板 | 屏幕 | 状态 / 版本 | 说明文档 |
|---|---|---|---|---|
| **`main` / `lichuang`** | 立创·实战派 / Szpi ESP32-S3 | 320×240 横屏 ST7789 | [v1.4.5](https://github.com/wangwh202412/muse-gadget-esp32/releases/tag/v1.4.5) | [README-lichuang.md](README-lichuang.md) |
| **`waveshare-2.16`** | Waveshare ESP32-S3-Touch-AMOLED-2.16 | 480×480 AMOLED | [waveshare-2.16-v1.0.2](https://github.com/wangwh202412/muse-gadget-esp32/releases/tag/waveshare-2.16-v1.0.2) | 切换分支查看 `README-waveshare-216.md` |

- 默认分支板卡 ID：`lichuang_dev`（ESP32-S3R8，**16 MiB Flash + 8 MiB Octal PSRAM**）
- 开发环境：**ESP-IDF v6.0.3**

> 这是社区维护的 ESP32-S3 开发板适配仓库，不是 Meta 官方支持的板卡配置。

## 功能概览

- **硬件驱动**：320×240 ST7789 横屏、FT6336 触摸、PCA9557 IO 扩展、SY6302 电量计（`0x55`）、ES8311 扬声器、ES7210 双 MEMS 麦克风、BOOT 说话/配对确认键。
- **Muse 功能**：BLE 配对、Wi-Fi 配网、语音笔记、文字/音频回复、实验性实时语音通话、BLE/VM 防断连修复。
- **扩展功能**：首页 5 天天气与自适应 AQI、充电闪电电池显示、Komari 服务器状态、Antigravity 用量与额度、Xiaozhi 语音助手、GC0308 相机、TF 卡浏览/图片/旋转黑胶 MP3 播放器/本地文件服务、yoRadio 网络收音机（45 台）及循环左右滑动。
- **双回复语音**：本地 ESP32 中文 TTS 与 Volcano / 豆包在线 TTS 可在设备设置中切换。

## 页面预览（截图）

> 所有截图均已脱敏（隐藏真实 Wi-Fi 名称、服务器域名/节点、URL 与 Token；部分页面采用示例数据渲染，实机界面一致）。

### 立创·实战派 ESP32-S3（320×240 横屏）

| 首页 / 天气与电量 | Antigravity 用量与额度 | 网络收音机（yoRadio） |
| :---: | :---: | :---: |
| <img src="docs/images/lichuang/home.png" width="260" alt="立创首页" /> | <img src="docs/images/lichuang/antigravity.png" width="260" alt="立创 Antigravity" /> | <img src="docs/images/lichuang/radio.png" width="260" alt="立创收音机" /> |

> 立创分支的 Komari、小智、Muse 表情、TF 黑胶 MP3 播放器与设置页与微雪 2.16 共享同一套 UI 架构，并已按 320×240 横屏完成适配。

### Waveshare ESP32-S3-Touch-AMOLED-2.16（480×480 方屏）

| 首页 / 天气（实机） | Komari 服务器监控 | Antigravity 用量与额度 |
| :---: | :---: | :---: |
| <img src="docs/images/waveshare-2.16/home.png" width="240" alt="微雪首页" /> | <img src="docs/images/waveshare-2.16/komari.png" width="240" alt="微雪 Komari" /> | <img src="docs/images/waveshare-2.16/antigravity.png" width="240" alt="微雪 Antigravity" /> |

| 赛博鱼缸 | 小智语音助手 | Muse 表情（实机） |
| :---: | :---: | :---: |
| <img src="docs/images/waveshare-2.16/aquarium.png" width="240" alt="微雪赛博鱼缸" /> | <img src="docs/images/waveshare-2.16/xiaozhi.png" width="240" alt="微雪小智" /> | <img src="docs/images/waveshare-2.16/face.png" width="240" alt="微雪 Muse 表情" /> |

| TF 旋转黑胶 MP3 | 网络收音机（yoRadio） | 设置（实机已脱敏） |
| :---: | :---: | :---: |
| <img src="docs/images/waveshare-2.16/mp3-player.png" width="240" alt="微雪 MP3 播放器" /> | <img src="docs/images/waveshare-2.16/radio.png" width="240" alt="微雪收音机" /> | <img src="docs/images/waveshare-2.16/settings.png" width="240" alt="微雪设置" /> |

## 回复语音

进入设备：**Settings → Muse reply voice**。

| 引擎 | 特性 | 配置 |
|---|---|---|
| **ESP32 local Chinese** | ESP-SR `xiaole` 离线中文合成；不依赖网络和 API Key | 默认可用 |
| **Volcano TTS** | 火山引擎 / 豆包 `seed-tts-2.0` 在线流式合成；当前固定标准小何音色 | 在设备输入 API Key |

当前选择会在菜单中显示对勾，Settings 根目录也会显示正在使用的引擎。Volcano API Key 通过密码式输入框保存到**设备本机 NVS**；不会写入源码、构建配置、串口日志或 Git。未设置 Key 时选择 Volcano 会自动回退到本地语音。

## v1.4.5 升级重点（2026-12-31）

- **播放 MP3 / 网络收音机期间禁止自动休眠**：在 `check_sleep()` 中加入 `muse_radio_is_busy()` / `muse_tf_media_is_busy()` 检查，修复 2 分钟自动息屏切回 Face 页打断播放的问题（微雪 2.16 `waveshare-2.16-v1.0.2` 同步修复）。
- **休眠防闪屏**：背光 PWM 时钟从 `LEDC_AUTO_CLK`（APB）切至 `LEDC_USE_XTAL_CLK`，`set_brightness(0)` 改为 `ledc_stop(..., 1)` + `gpio_hold_en(LCD_BL)`，并在 `panel_sleep()` 中补齐 `DISPOFF`/`DISPON` 顺序。
- **免 `BOOT` 键触屏操作替代**：电池息屏休眠期间每 `200 ms` 轮询 FT6336 `TD_STATUS` 支持轻点屏幕唤醒（防误触抬手后唤醒）；小智页右上角新增「开始对话 / 结束对话」触控胶囊按钮。

## v1.4.4 升级重点（2026-12-30）

- **修复长休眠后按 `BOOT` 无法唤醒（`3cea9ad`）**：在 `on_button_line()` 中锁存 `s_wake_gpio`（确保 poll 前已松开的短按也能被识别），关闭 `CONFIG_PM_SLP_SPIRAM_HALFSLEEP_ENABLED`，并在立创板上禁用自动 `WIFI_NAP_MS`（保留息屏 `display_pause()` + Light Sleep + `WIFI_PS_MAX_MODEM`，避免长时间极端低负载触发 `AK8052` 电源关断）；经整夜待机实测多次唤醒正常。

## v1.4.3 升级重点（2026-12-29）

- **修复 Muse 对话 1–2 轮必现死机重启（`7c561a8`）**：定位乐鑫预编译库 `libesp_tts_chinese.a`（`xiaole_20220719`）的 Bug——`esp_tts_parser_chinese_symbol()` 遇到中文问号 `？`（`U+FF1F`）或全角点号 `．`（`U+FF0E`）时错误查询 `"long"` 而非 `"long pause"`，导致 `assert(syll_idx >= 0)` 崩溃重启；在送入 `esp_tts_parse_chinese()` 前映射为 `，`（`U+FF0C`，`short pause`），保留自然停顿并彻底根除崩溃。

## v1.4.2 升级重点（2026-12-29）

- **电池自动 Light Sleep 与续航优化**：移植微雪 2.16 电源管理配置（`PM_ENABLE`、`TICKLESS_IDLE`、`BT_CTRL_MODEM_SLEEP`、`USJ_NO_AUTO_LS_ON_CONNECTION`，关闭 `PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP` 与 `ESP_SLEEP_GPIO_RESET_WORKAROUND`）；新增 `display_pause()`（停 LVGL 与 FT6336 轮询、关功放 `PCA9557_PA_EN`，**不**发无法唤醒的 `0xA5=0x03`）和 `BOOT`（GPIO0）中断唤醒；2 分钟后自动断 Wi-Fi（收音机/TF 媒体播放中不休眠）；息屏暂停天气 / Komari / Antigravity 后台 HTTP 轮询。
- **唤醒体验修复**：`SY6302_IDLE_MA` 设为 `0` 并在唤醒瞬间立即刷新 `read_power()`，消除不插电唤醒瞬间的绿色充电闪电误显；息屏按 `BOOT` 改为纯唤醒并吞掉按下/松开，不误触发 Muse 对话。
- **取消自动返回主页**：移除 Face 页空闲 `45 s` 自动滑回 Home 和弹窗菜单 `30 s` 自动关闭逻辑。

## v1.4.1 升级重点（2026-12-28）

- **SY6302 电量计深度修复**：通过充/放电 64 字节全寄存器对比实测，确认 `0x00..0x01` 在放电时锁死高值、`0x04..0x05` 并非独立电流、`0x08..0x09` 随充电时间漂移、`0x0E` `bit 5` 为充电状态位；现改为单次连读 **`0x3A..0x3D`**（真实有符号电流 `~mA` + 实时端电压 `mV`），按实测等效直流内阻 **`118 mΩ`** 做 `I × R` 开路电压补偿，叠加 `3:1` EMA 滤波与 `±1%` 限速，彻底解决复位丢电量、充电丢闪电和插拔电量跳变（`96% ↔ 89%`）。

## v1.4.0 升级重点（2026-12-28）

- **新增页面与交互**：移植 yoRadio **网络收音机**（45 个电台、三色 VU 表）、**Antigravity 用量与额度页**（Komari 后，`Settings → Antigravity` 配置 URL/Token），以及首页 ↔ 设置页 **循环左右滑动**。
- **首页升级**：新增 **SY6302 I2C 电量计**、常显电池百分比与绿色充电闪电图标；天气卡重构为 **未来 5 天预报（不含今天，简洁 6 行）**、22×22 小图标、5 日温差条与自适应宽度 AQI 胶囊。
- **TF 旋转黑胶 MP3 播放器**：适配 320×240 横屏的旋转黑胶唱片、青色追踪弧、音质信息、进度圆点与圆形控制钮；播放/看图时隐藏页面圆点。
- **防断连与内存优化**：合入 BLE 延迟断连句柄绑定（#739）与 `vm_auth_refresh_task` 重试；开启 `-Os`、`ALWAYSINTERNAL=1024` 并将大 BSS 迁至 PSRAM。实测镜像 **`3.69 MB`**（12 MB 分区剩 **`8.31 MB / 69.2%`**），稳态 **`int=48K/36K min=7K dma=41K/36K psram=774K`**。

完整的功能、分区、资源、火山 TTS 设置和限制请见：

- [立创版本完整说明（中文）](README-lichuang.md)
- [v1.4.5 Release Notes](https://github.com/wangwh202412/muse-gadget-esp32/releases/tag/v1.4.5)
- [waveshare-2.16-v1.0.2 Release Notes](https://github.com/wangwh202412/muse-gadget-esp32/releases/tag/waveshare-2.16-v1.0.2)
- [v1.4.4 Release Notes](https://github.com/wangwh202412/muse-gadget-esp32/releases/tag/v1.4.4)
- [waveshare-2.16-v1.0.1 Release Notes](https://github.com/wangwh202412/muse-gadget-esp32/releases/tag/waveshare-2.16-v1.0.1)
- [v1.4.3 Release Notes](https://github.com/wangwh202412/muse-gadget-esp32/releases/tag/v1.4.3)
- [v1.4.2 Release Notes](https://github.com/wangwh202412/muse-gadget-esp32/releases/tag/v1.4.2)
- [v1.4.1 Release Notes](https://github.com/wangwh202412/muse-gadget-esp32/releases/tag/v1.4.1)
- [v1.4.0 Release Notes](https://github.com/wangwh202412/muse-gadget-esp32/releases/tag/v1.4.0)
- [v1.3.0 Release Notes](https://github.com/wangwh202412/muse-gadget-esp32/releases/tag/v1.3.0)

## 快速构建与刷写

```sh
cd esp32
source "$HOME/esp/esp-idf-v6.0.3/export.sh"
tools/muse/board.sh build lichuang
idf.py -B build-muse-lichuang-dev -p /dev/cu.usbmodem31301 flash
```

串口名称随系统而不同。请优先使用 ESP32-S3 的原生 USB Serial/JTAG 端口。

### Flash 布局

| 分区 | 大小 | 用途 |
|---|---:|---|
| `nvs` | 48 KiB | Wi-Fi、配对、设置和可选 Volcano API Key |
| `ota_0` | 12 MiB | 唯一应用槽 |
| `voice_data` | 3 MiB | `xiaole` 离线语料 |

该布局仅适用于 USB 串口刷写：**没有第二 App 槽，也不支持 OTA 回滚**。升级既有设备时不要执行 `erase-flash`，否则会丢失 NVS 内的 Wi-Fi、配对、设置和已保存 API Key。

## 已知限制

- `xiaole` 为紧凑型离线中文声库，自然度低于云端大模型 TTS，且没有离线台湾普通话音色。
- Volcano TTS 当前固定为标准小何音色；台湾腔及其他在线音色尚未做成设备端选项。
- 若已经获取 VM 信息但 `/v1/noise` WebSocket 返回 HTTP 502，通常属于 Muse 云端 VM、网关或账号访问状态，不是板端显示、音频或本地 TTS 故障。

## 上游与许可证

本项目以 Meta 的 [muse-gadget-sdk](https://github.com/facebookincubator/muse-gadget-sdk) 为上游基础，保留其原始目录、版权声明及第三方许可证。除另有说明的第三方文件外，项目沿用 [Apache License 2.0](LICENSE)。

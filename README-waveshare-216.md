# Waveshare ESP32-S3-Touch-AMOLED-2.16 — Muse Gadget

本分支（`waveshare-2.16`）是 Meta [muse-gadget-sdk](https://github.com/facebookincubator/muse-gadget-sdk) 面向 **Waveshare ESP32-S3-Touch-AMOLED-2.16**（480×480 圆角方屏，CO5300 AMOLED，CST9217/CST9220 触摸，QMI8658 IMU）的社区增强版本。

> 同仓库的另一分支 `lichuang` / `main` 面向 **立创·实战派 ESP32-S3（320×240 横屏）**，两块开发板的硬件与上游基线不同，请按板型切换对应分支。

## 功能亮点

- **页面顺序**（支持首页 ↔ 设置页循环左右滑动）：  
  `Home → Komari → Antigravity → 赛博鱼缸 → 小智 → Face → TF → Radio → Settings`
- **首页 / 天气**：双层顶栏、电池框与闪电图标、40 px 时钟与原生冒号、胶囊 AQI 标签、36×36 图标、双色温度区间条、今天 / 未来 5 天预报卡片。
- **Komari 页面**：服务器状态轮播与 3 张彩色进度条卡片（面板 URL 仅存于设备 NVS 或被忽略的构建配置中）。
- **Antigravity 用量与额度页**：展示 `WEEKLY USED` 估算、`NEXT RESET` 倒计时与 4 条独立进度条（`Gemini 5h` / `Gemini Weekly` / `3rd Party 5h` / `3rd Party Weekly`）；URL 与 Bearer Token 默认空，需在 `Settings → Antigravity` 配置。
- **赛博鱼缸**：移植自 `6xdax/holocubic-cyber-aquarium` 至 LVGL 9（2× 整数放大至 480×480、13 种像素鱼与生态循环、点击/摇一摇喂食、触屏选鱼/添加/重置、NVS 存档、切离自动暂停）。
- **网络收音机**：yoRadio 风格，内置 45 个电台（23 个直链 + 22 个蜻蜓地方台，含预置 MP3）、20×10 三色 VU 表、256 KB PSRAM 环形缓冲、TF 自定义电台列表 `/sdcard/radio.txt`。
- **TF 卡旋转黑胶 MP3 播放器**：480×480 旋转黑胶唱片、码率/采样率信息、进度圆点、防止 `THINKING` 中断播放。
- **双引擎回复语音**：`Settings → Muse reply voice` 可在 `ESP32 local Chinese`（ESP-SR `xiaole` 离线中文，默认）与 `Volcano TTS`（Key 仅存设备 NVS）之间切换。
- **QMI8658 自动旋转**：对齐 `MADCTL = 0xA0`，支持四向画面与触摸旋转，`Settings` 内提供开关（默认关，NVS 持久化）。
- **防断连修复与内存优化**：合入 BLE 控制队列修复与 #739、`vm_auth_refresh_task` 重试；`-Os` 编译、`ALWAYSINTERNAL=1024`，Komari / Xiaozhi / Antigravity 大静态 BSS 移入 PSRAM。

## 页面预览（截图）

> 所有截图均已脱敏（隐藏真实 Wi-Fi 名称、服务器域名/节点、URL 与 Token；部分页面采用示例数据渲染，实机界面一致）。

| 首页 / 天气（实机） | Komari 服务器监控 | Antigravity 用量与额度 |
| :---: | :---: | :---: |
| <img src="docs/images/waveshare-2.16/home.png" width="240" alt="微雪首页" /> | <img src="docs/images/waveshare-2.16/komari.png" width="240" alt="微雪 Komari" /> | <img src="docs/images/waveshare-2.16/antigravity.png" width="240" alt="微雪 Antigravity" /> |

| 赛博鱼缸 | 小智语音助手 | Muse 表情（实机） |
| :---: | :---: | :---: |
| <img src="docs/images/waveshare-2.16/aquarium.png" width="240" alt="微雪赛博鱼缸" /> | <img src="docs/images/waveshare-2.16/xiaozhi.png" width="240" alt="微雪小智" /> | <img src="docs/images/waveshare-2.16/face.png" width="240" alt="微雪 Muse 表情" /> |

| TF 旋转黑胶 MP3 | 网络收音机（yoRadio） | 设置（实机已脱敏） |
| :---: | :---: | :---: |
| <img src="docs/images/waveshare-2.16/mp3-player.png" width="240" alt="微雪 MP3 播放器" /> | <img src="docs/images/waveshare-2.16/radio.png" width="240" alt="微雪收音机" /> | <img src="docs/images/waveshare-2.16/settings.png" width="240" alt="微雪设置" /> |

## v1.0.2 升级内容（2026-12-31）

- **播放网络收音机 / TF 卡 MP3 期间禁止自动休眠**：在 `muse_input.c` 新增 `media_busy()`（检查 `muse_radio_is_busy()` 与 `muse_tf_media_is_busy()`），同时接入 `check_sleep()`（刷新 `held_seen_us`，停止播放后重新完整计时）和 `update_power()`，防止 2 分钟自动息屏打断播放；已实机刷写验证。

## v1.0.1 升级内容（2026-12-30）

- **修复本地中文 TTS 遇到中文问号 `？` / 全角点号 `．` 闪退重启（`0ad84cd7`）**：在 `muse_tts_engine.c` 的 `local_tts_sanitize()` 中将 `U+FF1F` 和 `U+FF0E` 映射为 `U+FF0C`（`，`，`short pause`），规避乐鑫 `libesp_tts_chinese.a`（`xiaole_20220719`）查询 `"long"` 导致的 `assert(syll_idx >= 0)` 崩溃；实机验证通过。

## 实测资源占用

- **固件大小**：`muse-gadget.bin` = `0x3b1000`（`3.69 MB`），`ota_0`（4 MB）**剩余 `316.0 KB`（8%）**。
- **运行态心跳**（`wifi=up ws=up raw=up`）：`int=33K/24K min=27K dma=29K/24K psram=709–714K`。

## 构建与刷写

需要 **ESP-IDF v6.0.3**，使用配置文件 `esp32/devices/sdkconfig.muse-waveshare-s3-216-lichuang`。

```sh
cd esp32
# 首次构建按 board.sh / idf.py 指定 waveshare-2.16 配置
idf.py -B build-muse-waveshare-s3-216-lichuang-bench -p /dev/cu.usbmodem11201 flash
```

升级既有设备时请**不要**执行 `erase-flash`，仅刷写 `0x20000` App 分区，以保留 NVS、TF 卡与 `voice_data` 语音库。个人 `CONFIG_MUSE_AGY_URL` / `CONFIG_MUSE_AGY_TOKEN` / `CONFIG_MUSE_KOMARI_URL` / SDK Token 均不得提交进仓库。

## 开源协议说明

- 除另有说明的第三方代码外，本项目沿用上游 Meta `muse-gadget-sdk` 的 **Apache License 2.0**（见 `LICENSE`）。
- **特别说明**：赛博鱼缸模块（`esp32/components/muse/muse_aquarium.*` 与 `esp32/components/muse/aquarium/*`）移植自 [`6xdax/holocubic-cyber-aquarium`](https://github.com/6xdax/holocubic-cyber-aquarium)，适用 **GPL-3.0** 协议。再分发时请遵守 GPL-3.0 相关条款。

# 立创·实战派 ESP32-S3 的 Muse Gadget（lichuang-dev）

这是 Meta [Muse Gadget SDK](https://github.com/facebookincubator/muse-gadget-sdk) 面向 **LCKFB 立创·实战派 / Szpi ESP32-S3** 开发板的社区移植版本。板卡 ID 为 `lichuang_dev`，采用 ESP32-S3R8（16 MiB Flash、8 MiB Octal PSRAM）。

> 本仓库是立创板适配与功能扩展版本，不是 Meta 官方支持的板卡配置。请使用 ESP-IDF **v6.0.3** 构建。

## 当前功能

### 板卡与基础能力

- **显示与交互**：320×240 横屏 ST7789、FT6336 触摸、PCA9557 IO 扩展器、GPIO42 反相背光；支持首页 ↔ 设置页循环左右滑动。
- **电源与电量计**：SY6302 I2C 电量计（`0x55`），单次连读 `0x3A..0x3D`（真实有符号电池电流 `~mA` 与实时端电压 `mV`）并按 `118 mΩ` 等效内阻做 `I × R` 开路电压补偿 + EMA 平滑，结合状态字节 `0x0E` `bit 5` 判断充电；首页顶栏常显稳定电量百分比、白色/绿色电池框与充电闪电图标。
- **音频**：ES8311 扬声器 Codec、ES7210 双 MEMS 麦克风 Codec；支持 Muse 语音笔记、语音回复及实验性实时语音通话。
- **按键与配对**：BOOT / GPIO0 作为说话键和配对确认键。
- **网络与 Muse 账号**：Wi-Fi 配网、BLE 配对、Muse Link/VM 会话，以及网络代理配置均沿用 SDK 能力；包含 BLE 延迟断连绑定（#739）与 `vm_auth_refresh_task` 重试防断连修复。
- **扩展硬件**：GC0308 相机（照片笔记、Home Link 相机命令、Xiaozhi MCP 工具）与 TF 卡（挂载、文件浏览、图片查看、旋转黑胶 MP3 播放器和本地 HTTP 文件服务）。

### 页面与应用

页面顺序（支持循环左右滑动）：**Home → Komari → Antigravity → Xiaozhi → Face → TF → Radio → Settings**。

- **首页 / 天气**：时间、日期、顶栏电池与充电闪电图标、上海天气（未来 5 天不含今天、22×22 小图标、5 日相对温差条）和自适应宽度空气质量胶囊；天气来自 Open-Meteo，无需 API Key。
- **Komari 页面**：服务器状态轮播，包括在线状态、CPU、内存、磁盘、网络、运行时间和套餐到期信息。面板地址从设备 Settings 设置并保存到 NVS，不随源码发布。
- **Antigravity 页面**：展示 `WEEKLY USED` 估算、`NEXT RESET` 倒计时及 4 条独立额度条（`Gemini 5h` / `Gemini Weekly` / `3rd Party 5h` / `3rd Party Weekly`）。Relay URL 与 Bearer Token 仅在设备 `Settings → Antigravity` 或被忽略的构建配置中保存，不随仓库提交。
- **Xiaozhi 页面**：兼容 xiaozhi-esp32 协议的语音助手；支持官方服务或在 Settings 中配置自建服务。
- **Muse 页面**：Muse 对话、语音笔记、回复字幕和语音播放。
- **TF 页面**：浏览 TF 卡内容、查看图片、**旋转黑胶 MP3 播放器**（顶栏 `< 列表` / `第 X / Y 首` / `■ 停止`、采样率/码率信息、带圆点进度条、圆形控制钮与音量条，后台播歌时显示深蓝迷你播放条）及本地文件服务。
- **网络收音机页面**：yoRadio 风格，内置 45 个电台（23 个直链 + 22 个蜻蜓地方台，含预置 MP3）、20×7 三色 VU 表、NVS 记忆末次电台及 TF 自定义列表。

### 设置与回复语音

- **Brightness**：亮度已位于 Settings 根目录，进入后可调整屏幕亮度及文字大小。
- **Muse reply voice**：独立的回复音色子菜单；根目录显示当前引擎，子菜单用对勾标记当前选择。
- **ESP32 local Chinese**：ESP-SR `xiaole` 离线中文 TTS。语料从独立 Flash 分区映射读取，合成 PCM 直接复用既有 Muse 回复音频链路，无需网络或 API Key。
- **Volcano TTS**：火山引擎 / 豆包 `seed-tts-2.0` 在线流式 TTS；当前固定音色为 `zh_female_xiaohe_uranus_bigtts`。API Key 从设备的密码式输入框保存到本机 NVS，源码、构建配置与串口日志均不保存或输出它。
- 选择 Volcano TTS 但未保存 API Key 时，回复会自动回退到本地 `xiaole`。

## v1.4.5 升级内容（2026-12-31）

`v1.4.5` 包含休眠防闪屏、免 `BOOT` 键触屏唤醒与小智对话按钮，以及媒体播放防自动休眠：

1. **修复休眠瞬间背光闪烁**（`board_lichuang_dev.c`）：
   - 背光 `bl_timer` 时钟源从 `LEDC_AUTO_CLK`（ESP32-S3 默认优先选中 `APB_CLK`）切换至 `LEDC_USE_XTAL_CLK`，避免降频与 Light Sleep 门控时钟造成抖动。
   - `set_brightness(0)` 时直接 `ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 1)` 并 `gpio_hold_en(LCD_BL)`，消除低电平有效背光 `1023/1024` 占空比毛刺；开机与 `pct > 0` 时先 `gpio_hold_dis(LCD_BL)` 再恢复 PWM。
   - `panel_sleep(true)` 先发 `DISPOFF` 再发 `SLPIN`，唤醒时先 `SLPOUT` 再 `DISPON`。
2. **新增免 `BOOT` 键触屏方案**（`board_lichuang_dev.c`、`muse_xiaozhi.c`）：
   - 电池息屏休眠期间在 `wait_buttons()` 中每 `200 ms` 轮询 FT6336 `TD_STATUS`（等待松手后唤醒，防误触下层控件），即使物理 `BOOT` 按键损坏也可轻点屏幕唤醒。
   - 小智页面右上角新增「开始对话 / 结束对话」圆形胶囊按钮，并同步更新底部提示文字。
3. **媒体播放期间禁止自动休眠**（`muse_input.c`）：
   - 在 `check_sleep()` 中增加 `muse_radio_is_busy()` 和 `muse_tf_media_is_busy()` 检查，修复播放网络收音机 / TF 卡 MP3 或看图时被 2 分钟自动休眠切回 Face 页打断的问题；停止或离开页面后恢复正常休眠。

## v1.4.4 升级内容（2026-12-30）

`v1.4.4` 修复了电池供电长时间休眠后按 `BOOT` 键无法唤醒、需长按 `POWER` 重新开机的问题（`3cea9ad`）：

1. **锁存 `BOOT` 唤醒中断**：在 `muse_board.c` 的 `on_button_line()` 回调中锁存 `s_wake_gpio`；若短按在主循环 `poll` 前已完成松开，仍补发 `MUSE_BTN_TALK_PRESS | MUSE_BTN_TALK_RELEASE`，防止丢失唤醒事件。
2. **关闭 PSRAM 半休眠**：在 `sdkconfig.muse-lichuang-dev` 中关闭 `CONFIG_PM_SLP_SPIRAM_HALFSLEEP_ENABLED`。
3. **立创板禁用自动 Wi-Fi nap**：在 `muse_input.c` 的 `CONFIG_MUSE_BOARD_LICHUANG_DEV` 下禁用 `WIFI_NAP_MS`（保留 `display_pause()` + 自动 Light Sleep + `WIFI_PS_MAX_MODEM`、最长 1 s 轮询），防止极低负载下触发板上 `AK8052` 电源管理芯片自动关断。
- **实测**：经过整夜长休眠后多次按 `BOOT` 均能稳定唤醒。

## v1.4.3 升级内容（2026-12-29）

`v1.4.3` 修复了使用本地中文 TTS（ESP-SR `xiaole`）时 Muse 对话 1–2 轮触发断言重启的问题：

- **根因**（串口回溯 + 反汇编定位）：预编译库 `libesp_tts_chinese.a`（`xiaole_20220719`）的 `esp_tts_parser_chinese_symbol()` 在遇到中文问号 **`？`（`U+FF1F`）** 或全角点号 **`．`（`U+FF0E`）** 时传给 `esp_get_syll_index()` 的字符串写成了 **`"long"`**（而日志打印 `"long pause"`），查表返回 `-1` 后在 `esp_tts_utt_append`（`esp_tts_parser.c:93`）触发 `assert(syll_idx >= 0)` 整机重启。
- **修复**（`7c561a8`）：在 `muse_chat_session.cpp` 送入 `esp_tts_parse_chinese()` 前将 `U+FF1F` / `U+FF0E` 映射为 `U+FF0C`（`，`，`short pause`），保留自然停顿；注：因 `esp_tts_utt_append` 与调用方位于同一 `.o` 目标文件内，不使用无效的 `ld --wrap`。
- **实测**：连续多轮含中文问号回复均正常播报无重启；同时验证 `v1.4.2` Light Sleep 在电池息屏期间达 **`screen_off=22.9%` / `slept=18.3%`（约 80% 睡眠率，`sleeps=324`）**。

## v1.4.2 升级内容（2026-12-29）

`v1.4.2` 重点引入电池供电自动 Light Sleep 续航优化，并完善唤醒体验与页面停留策略：

1. **电池自动 Light Sleep 与后台省电**（`65203b6`）
   - 在 `sdkconfig.muse-lichuang-dev` 开启 `CONFIG_PM_ENABLE`、`CONFIG_FREERTOS_USE_TICKLESS_IDLE`、`CONFIG_BT_CTRL_MODEM_SLEEP`、`CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION`、`CONFIG_PM_LIGHT_SLEEP_CALLBACKS`、`CONFIG_PM_PROFILING`；关闭 `PM_POWER_DOWN_CPU_IN_LIGHT_SLEEP`（省 `8.5 KB` 内部 RAM）与 `ESP_SLEEP_GPIO_RESET_WORKAROUND`（防 GPIO42 反相背光与功放脚浮空）。
   - `board_lichuang_dev.c` 新增 `display_pause()`（仅暂停 LVGL 定时器与 FT6336 I2C 轮询，同时关闭 `PCA9557_PA_EN` 功放；**不**发送因无独立 RST 脚而无法唤醒的 `0xA5=0x03` 深睡指令）与 `wait_buttons()`（`BOOT` / `GPIO0` 中断唤醒）。
   - 电池息屏且媒体/语音空闲时进入自动 Light Sleep，2 分钟后进入 Wi-Fi nap 断开 Wi-Fi；`muse_input.c` 在网络收音机或 TF 卡媒体忙碌时不进休眠。
   - `muse_home.c`、`muse_komari.c`、`muse_agy.c` 在息屏期间暂停后台 HTTP 轮询。
   - 实测开机 `muse: ready` 内部 RAM 剩 **`39,907 B`**（较无 PM 仅多占约 `5 KB`），`>nap` 全链路正常。

2. **唤醒体验修复**（`65203b6`）
   - `SY6302_IDLE_MA` 设为 `0`（避免轻睡眠低放电电流被误判为 USB 在线而闪现绿色充电闪电），并在唤醒瞬间立即刷新 `read_power()`。
   - 立创板上 `POWER` 键仅连接硬件自锁芯片 `AK8052`，未接 ESP32 GPIO；因此在息屏状态下按 `BOOT` 改为**纯唤醒并吞掉按下+松开**，不会误触发 Muse 对话。

3. **取消自动返回主页/菜单**（`ee6f86d`）
   - 移除 `muse_ui.c` 中 Face 页空闲 `45 s` 自动滑回 Home 的逻辑。
   - 移除 `muse_menu.c` 中弹窗菜单 `30 s`（`IDLE_CLOSE_S`）自动关闭回 Face 的逻辑。

## v1.4.1 升级内容（2026-12-28）

`v1.4.1` 为 `v1.4.0` 的电源与电量计专项修复版本，通过 NVS 持久化采集充/放电 64 字节全寄存器对比，彻底定位并修复了 `SY6302` 的全部显示异常：

1. **修复复位后电池消失 / 误判为 USB 供电**（`d6f84a8`）
   - 将 I2C 超时从 `50 ms` 放宽至 `100 ms`，增加 10 秒限频错误告警日志。
2. **修复充电时绿色边框与闪电图标丢失**（`54325b0`）
   - 充电判定改为依据 `0x0E` `bit 5 (0x20 == 0)`，不再被异常电流读数误判。
3. **重做 `SY6302` 电量算法，消除充电反向掉电与插拔跳变**（`f733f69`、`2e15853`）
   - 实测确认：`0x00..0x01` 放电时锁死高值、`0x04..0x05` 并非独立电流、`0x08..0x09` 充电期间随时间向上漂移、`0x3A..0x3B` 为真实有符号电流（`+`充电/`-`放电）、`0x3C..0x3D` 为实时端电压。
   - 改为连读 `0x3A..0x3D`，按实测直流内阻 **`118 mΩ`** 做 `V_ocv = V_3C - I_3A × 118 mΩ` 补偿（限幅 `±150 mV`），映射到 1S 锂电 OCV 曲线并叠加 `3:1` EMA 滤波与 `±1%` 限速；实测插/拔 Type-C 电量稳定在 **`93%–94%`** 不再跳变。
   - USB 在线判定改为 `status_chg || i_curr >= -25`。

## v1.4.0 升级内容（2026-12-28）

`v1.4.0` 在 `v1.3.0` 基线上移植了微雪 2.16 分支的核心功能、防断连修复与内存优化，并针对立创 320×240 横屏和 SY6302 电量计完成适配：

1. **防断连与稳定性修复**
   - BLE 延迟断连绑定具体连接句柄（#739），避免旧定时器误断开新连接。
   - `vm_auth_refresh_task` 创建失败自动重试，降低内存抖动导致的掉线风险。
   - MP3 播放器在 `THINKING` 状态下不再误打断播放，切歌等待旧任务退出延长至 500 ms，进度计算改用 `uint64_t` 防溢出。

2. **新增网络收音机与 Antigravity 用量页**
   - 移植 yoRadio 风格网络收音机（45 个内置电台、20×7 三色 VU 表、自适应 320×240 横屏）。
   - 移植 Antigravity 用量与额度页（位于 Komari 后），并在 `Settings → Antigravity` 提供 URL / Token 配置与手动刷新（仓库内 `CONFIG_MUSE_AGY_URL` / `CONFIG_MUSE_AGY_TOKEN` 保持为空）。
   - 新增页面循环左右滑动（`Settings ↔ Home`）。

3. **首页天气与电池显示升级**
   - 新增 **SY6302 I2C 电量计（`0x55`）驱动**；经实测确认 `0x0E` 为状态字节（充电时 `bit 5 / 0x20` 清零导致 `0x60=96` 跳成 `0x40=64`），改为用 **`0x36 / 0x08`（剩余容量 / 满充容量）** 准确计算电量百分比。
   - 首页时钟下方新增电池图标与常显百分比：充电/插 USB 时显示 9×12 绿色闪电图标与绿色电池框（`#28e19b`），不充电时白色电池框（低电 ≤15% 变红）。
   - 首页天气重构为 **未来 5 天预报（不含今天，方案 A 简洁 6 行）**，新增 7 个 22×22 预混合天气小图标与 5 日相对温差条；AQI 胶囊改为 `LV_FLEX_FLOW_ROW` 自适应宽度，修复“空气 中度/重度”文字溢出边框问题。

4. **TF 卡旋转黑胶 MP3 播放器**
   - 移植微雪旋转黑胶唱片播放器 UI 并适配 320×240 横屏：顶栏 `< 列表` / `第 X / Y 首` / `■ 停止`、72×72 旋转黑胶唱片与青色追踪弧、音质信息、带圆点进度条、圆形控制钮与音量条。
   - 播放或看图时自动隐藏底部页面圆点；退回列表保留深蓝卡片风格迷你播放条。

5. **空间与内部 RAM 优化**
   - 切换 `-Os` 编译、`CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=1024`，并将 Komari / Xiaozhi / Antigravity 大静态 BSS 迁入 PSRAM；同步修复 3 处 `-Werror=format-truncation=`。
   - **实测效果**：固件镜像 `0x3f1000 → 0x3b1000`（`3.69 MB`，12 MB 分区剩余 **`8.31 MB / 69.2%`**）；稳态内存从 `int=10–14K/3K min=0K dma=6–9K/2–3K` 提升至 **`int=48K/36K min=7K dma=41K/36K psram=774K`**（`wifi=up ws=up raw=up`）。

## v1.3.0 升级内容

`v1.3.0` 是立创 Szpi ESP32-S3 移植版的公开基线发布，重点升级如下：

1. **新增双引擎回复语音**
   - 增加 ESP32-S3 离线中文 TTS（ESP-SR `xiaole`）。
   - 增加可选 Volcano / 豆包在线 TTS；Key 改为设备端 NVS 保存，不再写入固件、源码或配置文件。
   - 本地与在线引擎共用原有回复播放管线，避免第二个 I2S 播放写入器造成音频冲突。

2. **重新设计回复音色设置**
   - 将 **Muse reply voice** 独立为 Settings 根目录入口。
   - 进入子菜单后可在 `ESP32 local Chinese` 与 `Volcano TTS` 间切换；当前选项有明确对勾。
   - 根目录同步显示当前正在使用的回复引擎，并显示 Volcano Key 是否已保存。

3. **调整设置页面结构**
   - 将 **Brightness** 从 Sound 页面移至 Settings 根目录。
   - 亮度和文字大小在独立亮度页面统一管理。

4. **扩展 Flash 分区以容纳离线声库**
   - 16 MiB Flash 调整为 **12 MiB 单 App 分区**和 **3 MiB `voice_data` 分区**。
   - `voice_data` 存放约 2.8 MiB 的 `xiaole` 中文声库；当前 App 镜像约 3.88 MiB，App 分区仍有约 **68% / 8.12 MiB** 可用空间。
   - 保留 NVS、OTA-data 和 PHY 分区的位置，以保护已有 Wi-Fi、配对、设置与保存的 Volcano API Key。

5. **实机验证**
   - 已验证显示、触摸、Wi-Fi、TF 卡、双 Codec 音频和本地中文 TTS 正常启动。
   - 启动日志会显示 `local Chinese TTS ready`，表示离线语料已正确从 `voice_data` 分区加载。

## Flash 布局与升级注意事项

| 分区 | 地址 | 大小 | 用途 |
|---|---:|---:|---|
| `nvs` | `0x11000` | 48 KiB | 配对、Wi-Fi、设置及可选 Volcano Key |
| `otadata` | `0x1D000` | 8 KiB | 启动选择数据 |
| `phy_init` | `0x1F000` | 4 KiB | 射频初始化数据 |
| `ota_0` | `0x20000` | 12 MiB | 唯一 App 槽 |
| `voice_data` | `0xC20000` | 3 MiB | ESP-SR `xiaole` 语料 |

这是**单 App、USB 串口刷写**布局：没有第二 App 槽，也不支持 OTA 回滚。升级时请不要运行 `erase-flash`，以免清除 NVS 中的配对、Wi-Fi、Settings 和 API Key。

## 构建与刷写

```sh
cd esp32
source "$HOME/esp/esp-idf-v6.0.3/export.sh"
tools/muse/board.sh build lichuang
idf.py -B build-muse-lichuang-dev -p /dev/cu.usbmodem31301 flash
```

串口名称因电脑而异。优先使用板载 ESP32-S3 的原生 USB Serial/JTAG 端口。刷写完成后，在 Muse App 中配对，并按 BOOT 键确认；Muse SDK token 可通过受支持的串口命令设置，或仅保存在被 Git 忽略的构建目录配置中。

## 使用 Volcano TTS

1. 在火山引擎/豆包语音控制台开通语音合成 2.0，并创建 **API Key**（不是 Access Key ID / Secret Access Key）。
2. 在设备上打开：**Settings → Muse reply voice → Volcano API key**。
3. 输入并保存 Key；页面显示 `Saved` 后，选择 **Volcano TTS**。
4. Key 只保存于本机 NVS。请勿把 Key 写入 `sdkconfig`、源码、Issue、日志或 Git 提交。

## 已知限制

- `xiaole` 是小型离线中文声库，音质、自然度和韵律不及云端大模型 TTS；当前没有离线台湾普通话音色。
- Volcano TTS 当前的 speaker 固定为标准小何；台湾腔/其他在线音色尚未做成设备端可选项。
- 3 MiB `voice_data` 分区接近被 `xiaole` 填满；若需要多个完整离线音色，需要重新规划 Flash 分区。
- 单 App 分区没有 OTA 回滚能力。
- 若日志显示已取得 VM 信息但 `/v1/noise` WebSocket 升级返回 HTTP 502，通常是 Muse 云端 VM/网关或账号访问状态问题，不是显示、音频或本地 TTS 故障。

## 版本记录

- **v1.4.0（2026-12-28）**：移植网络收音机（45 台）、Antigravity 用量页、循环左右滑动、BLE/VM 防断连修复、`-Os` 与 PSRAM BSS 内存优化；新增 SY6302 电量计（`0x36/0x08` 修复充电跳变）、首页电池闪电图标、未来 5 天天气预报（方案 A）与自适应 AQI 胶囊、TF 卡 320×240 旋转黑胶 MP3 播放器；实机验证 `ota_0` 剩 `8.31 MB / 69.2%`，稳态 `int=48K/36K min=7K dma=41K/36K psram=774K`。
- **v1.3.0（2026-12-18）**：公开基线发布；增加本地/Volcano 可选回复语音、音色选择子菜单、亮度根目录入口、12 MiB 单 App + 3 MiB 离线声库分区，并完成实机启动验证。
- **2026-12-08**：完成 `voice_data` 声库刷写及启动验证，确认 ESP-SR 本地中文 TTS 可用。

# ESP32-S3-RLCD-4.2 桌面天气 / 时钟 / 日程助手

基于 **原生 ESP-IDF v6.1** 的桌面助手固件：FreeRTOS 多任务调度 + LVGL v9.3 图形库，
在 4.2 英寸全反射单色屏（ST7305，400x300 横屏）上呈现三栏界面。

| 项目 | 选择 |
|---|---|
| 框架 | ESP-IDF **v6.1**（原生 `idf.py`，不使用 PlatformIO） |
| 图库 | LVGL **v9.3**（vendored 到 `components/lvgl/`） |
| JSON | cJSON（vendored 到 `components/json/`，IDF 6.1 已移除内置 `json`） |
| 构建 | CMake ≥ 3.22 + Ninja（IDF 自带） |
| 芯片 | ESP32-S3-WROOM-1-N16R8（16MB Flash + 8MB Octal PSRAM） |

> **从 PlatformIO 迁移说明**
> 本工程原先用 pioarduino（PlatformIO 的 ESP-IDF 集成，IDF 5.5.5）构建，
> 现已迁移到原生 ESP-IDF 6.1。迁移中解决的主要问题：
>   1. IDF 6.1 **移除了内置 `json` 组件**（cJSON）→ 改为 vendored 组件
>   2. IDF 6.1 的 **GCC 15 把新增警告当错误** → 修掉了若干真实的字符串截断问题
>   3. 组件 CMakeLists **不能再使用 `target_*` / `include_directories`**
>      （组件依赖解析阶段会以脚本模式重复 include，这些命令不可脚本化）
>   4. `lv_conf.h` 从"两份拷贝 + 同步脚本"改为**全工程唯一一份**
> 旧的 PlatformIO 配置文件已归档在 `_archive/`。

## 1. 功能

### 左上区：时间 + 天气 + 电费
- **大时钟**（40px，不再显示秒）；
  时间区与天气区按约 **3:2** 分栏，`x=140` 竖线分隔；
  长按 BOOT 切换 12/24 小时制；上电先播约 1.25 秒的
  **开机自检动画**（88:88 → 数字滚动锁定 → 落到真实时间，见 §7.8）
- **日期与农历**：主时钟下不再显示日期；右栏标题右侧显示 `2026/11`，副行仅显示农历并靠左对齐
- **右侧天气**：地名 / 当前温度+湿度 / 当天气温范围 / 天气情况+风力强度依次竖排，
  气温范围在当前温度下面，天气情况与风力强度合并显示，不再显示降水概率
- **状态栏温湿度与电费**：顶部状态栏继续靠左紧凑布局，在 Wi-Fi、蓝牙后显示
  `30.8℃ 43%` 和宿舍电费；低余额 / 欠费时电费块反色（见 §16）
- **气象预警**：日期行下面一行 12px 正文（左侧 2px 竖条），有预警才出现

### 左下区：通知栏 + 预留区

2026-10 改版：原来是 4 格仪表盘（102px），现在压成一条 24px 的**类手机通知栏**，
并且**贯穿整个屏幕**（8..392）。温湿度也并进了这一条。上方时钟空余空间已并入预留区，
预留区扩大为 244×176 并分成左右两栏，左侧为 Kimi 月额度与 5 小时额度短比例条，
右侧为 DeepSeek 的 `total_balance / deepseek_initial` 百分比短条及剩余余额文字；`deepseek_initial` 是可在设备配置中修改的百分比基准余额，默认 10 CNY。设备会保存上次成功查询的余额，发现余额上升时判定为充值，把当前余额设为新基准并恢复 100%。
开发板也可独立查询额度，结果优先于上位机转发；30 秒未收到上位机推送会显示离线。
协议与 Python 客户端见 [上位机接口开发文档](docs/host_interface.md)。

| 元素 | 表现 |
|---|---|
| 电池 | 28x16 电池框内显示百分比（`92%`），不再显示电压；与 Wi-Fi、蓝牙、服务灯一起靠左紧凑排列 |
| Wi-Fi | **图标出现 = 已连接**，不出现就是没连（不再写"未连接"） |
| 蓝牙 | **图标出现 = 广播中**；上位机通过 GATT 连接时暂停广播，断开后自动恢复 |
| 服务灯 | MQTT / NTP / 和风天气三者都正常只画一个**实心点**；<br>任一不正常画**空心点** + `XX未就绪`（只报第一个） |

服务灯的数据来自 `app_state` 的 `svc[]`（见 §17.0）：每个外部依赖在每次尝试后
都会写一条 `ok / latency_ms / reason`，通知栏只读 `ok`。

### 右栏：日日程视图
版式参照手机日历的日程页（2026-10 改版）：

- **标题带**：`今日日程` / `明日日程` + 日期，副行是「周五 · 农历九月初七」；
  当天是节日时副行直接写节日名（`周五 · 重阳节`）
- **周条**：周一到周日 7 列，目标日黑底白字，今天有边框，
  当天有日程的日期下面一个小黑点（一眼看出哪几天有课）
- **节日横幅**：当天是节日写「今天」，未来 7 天内有节日写「N天后」
  （截图里的「重阳节 2天后」就是这一档）；当天的「全天」日程也走这条横幅
- **日程卡片**：左边是「开始时间 ─ 结束时间」的竖排时间轴，右边标题（14px）+
  地点（12px）。卡片高 44px，标题与地点之间留 10px —— 38px 高的版本在真机上
  两行会挤在一起。纵向放得下 **4 张卡**（有节日横幅时 3 张），
  条目更多时提示带显示 `还有N项`；存储上限仍是 8 条/天（`SCHED_MAX_PER_DAY`）
- **滚动**：一天日程多于可见卡片时，KEY/BOOT 双击翻页，提示带显示 `1-3/5 · 双击翻`
- **整月日历**：BOOT 长按把周条换成 6x7 的整月网格（有日程的日子带小黑点），
  再按一次回到原样；展开时标题带和提示带仍在，列表暂时让位
- 内置网页控制台（`http://<设备IP>/`）：OTA 升级、日程导入/导出、
  实时日志、时钟与各传感器状态（见 §17）
- 单击 KEY 键在「今日 / 明日」之间切换
- 气象预警**不在右栏**：它显示在左上区日期行下面（见上）

> 农历换算与节日表在 `components/app_core/lunar.c`（1901–2099 查表），
> 不依赖 LVGL / NVS / 网络，配 `tools/lunar.py --selftest` 做交叉校验。

### 天气与校时
- **和风天气（QWeather）**：实时天气 + 3 日预报 + **恶劣天气预警**
- **NTP 校时**：阿里云 / 中国 NTP 池 / Cloudflare 三个源
- **PCF85063 RTC**：断网时用板载 RTC 起钟，联网后再回写校准

---

## 2. 硬件

| 项目 | 规格 |
|---|---|
| 主控 | ESP32-S3-WROOM-1-N16R8（双核 LX7 240MHz，16MB Flash + 8MB Octal PSRAM） |
| 屏幕 | 4.2" 全反射屏（RLCD），ST7305 控制器，**300×400 原生竖屏 → 本工程横屏 400×300**，**1bit 单色**，无背光无触摸 |
| 温湿度 | SHTC3（I2C 0x70） |
| RTC | PCF85063（I2C 0x51） |
| 电池 | 18650 座 + 充放电管理，电压经 1/3 分压进 ADC1_CH3 |
| 按键 | KEY = GPIO18，BOOT = GPIO0（均低电平有效） |
| 音频 | ES8311 + ES7210 + 双麦 + 喇叭（本工程未使用，为后续语音功能预留） |

### 引脚分配（来自原厂 `board_cfg.txt`，勿改）

```c
/* RLCD SPI */
DC   = GPIO5      CS   = GPIO40
SCK  = GPIO11     MOSI = GPIO12
RST  = GPIO41     TE   = GPIO6   (本工程未用)

/* I2C0 */
SDA  = GPIO13     SCL  = GPIO14

/* Micro SD（1 位 SDMMC） */
CLK  = GPIO38     CMD  = GPIO21     D0 = GPIO39

/* 其它 */
电池 ADC = ADC1_CH3 (GPIO4)     按键 = GPIO18 / GPIO0
```

### Micro SD 文件存储

开机把 FAT32 Micro SD 卡挂载到 `/sdcard`，挂载失败不会格式化卡片，也不会阻止系统启动。
挂载成功后自动创建 `/sdcard/{calendar,ota,data,log}`。网页控制台可以：

| 操作 | 位置 / 接口 |
|---|---|
| 保存/下载原始 ICS | `GET/POST /api/calendar/ics` → `/sdcard/calendar/calendar.ics` |
| **解析 ICS 并导入日程** | `POST /api/calendar/ics/import?days=N`（见下） |
| 上传/下载一般文件 | `GET/POST /api/file?name=...` → `/sdcard/data/<name>` |
| 删除一般文件 | `DELETE /api/file?name=...`（需令牌 + Origin 检查） |
| 查看卡状态与文件列表 | `GET /api/sd`（容量、`/sdcard/data` 列表、日志大小） |
| 查看运行日志尾部 | `GET /api/sd/log?tail=N`（512~16384，默认 4096） |

**ICS 导入（设备端解析）**：`POST /api/calendar/ics/import?days=N` 直接读 SD 卡上的
`/sdcard/calendar/calendar.ics`，在设备上展开 RRULE 子集后**原子替换**全部日程。
`days` 是展开窗口（今天 00:00 起算，默认 90，夹取 7~180）。

- 支持的 RRULE 子集：`FREQ=DAILY|WEEKLY|MONTHLY`、`INTERVAL=1..52`、`COUNT`、
  `UNTIL`、`BYDAY`（WEEKLY 必用）、`BYMONTHDAY`（MONTHLY 单值）；`WKST` 忽略。
  其它 FREQ / 参数（`BYHOUR`、`BYSETPOS`、`BYYEARDAY`、`±nMO`…）算"不支持"，
  整个 VEVENT 跳过并计入 `unsupported_rrule`。
- `DTSTART` 支持 `YYYYMMDD`（全天）、`YYYYMMDDTHHMMSS`（本地）、
  `YYYYMMDDTHHMMSSZ`（UTC，按当前时区偏移换成本地墙钟）；`EXDATE` 按
  "日期 + 开始时间"匹配跳过；`DTEND` 缺失时用 `DURATION`（`P#D` / `PT#H` /
  `PT#M`），都没有则定时事件默认 1 小时。
- 结果最多 **200 条**（`SCHED_MAX_EVENTS`）：窗口内先按 `(date,start,title)`
  去重排序，超出部分截断并计入 `dropped_cap`，不会静默丢数据。
- **导入前自动备份**当前全部日程到 `/sdcard/data/schedule_backup.json`
  （格式就是 `POST /api/sched` 的 `{"mode":"replace","items":[...]}`，可直接传回去恢复）。
  备份先写 `.tmp`、`fsync`，再通过 `.bak` 可恢复流程替换正式文件；**备份失败则中止导入**，旧日程一个字节都不动。
- 替换走 `scheduler_replace_all()`：先整体校验、一次 NVS commit，失败保留旧日程。
  网页「解析 ICS 并导入日程」按钮就是这个接口；「保存 ICS 到 SD 卡」仍然只保存原始文件。

RRULE 更复杂的写法（`YEARLY`、`BYDAY=1MO`、`BYSETPOS` 等）仍建议在电脑上跑
`tools/ics_to_schedule.py` 展开后走 `POST /api/sched`。

**运行日志落 SD**：`sd_log.c` 把 `esp_log` 旁路到 `/sdcard/log/app.log`（8KB PSRAM
流缓冲 + 4KB 批量追加，每批 `fclose`，最多每 1 秒 flush 一次）。单文件 256KB，
写满后 `app.1.log` 被删除、`app.log` 改名为 `app.1.log`、再新建 `app.log`，共保留
2 份。无卡、未挂载或写失败时只丢弃并限频告警（30 秒一条），不影响系统运行；
多任务写 StreamBuffer 使用临界区保护，日志读取与轮转互斥；OTA 暂停会等待当前写批结束。

**OTA 与 SD**：SD 卡可用时先把固件暂存到 `/sdcard/ota/firmware.bin`，再从该文件写入
备用 OTA 分区并执行 ESP-IDF 镜像校验。暂存是**尽力而为**的（2026-11 加固）：

- 读请求体**之前**先探测 SD：自动补齐 `/sdcard/{calendar,ota,data,log}` 目录项，
  写一个 5 字节探针文件并回读校验。**探测失败自动改为 HTTP 直写 Flash**，
  不会因为卡/文件系统异常让整次升级失败。
- 暂存先写 `firmware.bin.tmp`，`fflush` + `fsync` 后校验字节数再 rename 成
  `firmware.bin`。**rename 失败**（目录项丢失时会返回 `ENOENT`）时只要 `.tmp`
  仍可读且大小正确，就从 `.tmp` 继续回读写 Flash，不再返回 HTTP 500。
- 任何失败分支都会重跑一次目录补齐（`bsp_sdcard_ensure_dirs()`）并恢复运行日志
  落盘；目录项丢失后不必重启设备就能自愈（ICS 上传、一般文件、SD 日志同样受益）。
- **OTA 成功后默认删除暂存文件**；排障时用 `POST /api/ota?keep=1` 保留它
  （响应里 `"staged_kept":true`，从 `.tmp` 回读时 `"staged_from_tmp":true`），
  方便复测"目标文件已存在"的路径。

没有 SD 卡时保持原来的 HTTP 直写 Flash 路径。SD 卡不能替代 OTA 分区：ESP32-S3
启动引导仍从内部 Flash 读取应用。

**日程分区 sched2（2MB）**：早期固件把日程放在 32KB 的 `sched` NVS 分区。现在改为
`partitions.csv` 里的 `sched2`（2MB，NVS 型，占用原来未使用的 `storage` 偏移），
**旧 `sched` 分区原样保留、不改偏移、不删除**。升级后首次启动时，如果 `sched2`
里既没有 `events` 键、也没有 `seeded` 标记，固件会以只读方式打开旧 `sched` 分区，
把 `events / next_id` 一次性复制进 `sched2`，并在同一个 commit 里写入 `seeded`
标记（之后即使用户清空全部日程，也不会再把旧数据迁回来）。串口会打印：

```
I (xxx) sched: 从旧 sched 分区迁移 194 条日程到 sched2（旧分区数据保留，不删除）
```

迁移失败只打 `ESP_LOGW`，旧分区数据一个字节都不会动，下次启动会重试。所以升级
**不需要** `erase-flash`，板上已有的日程不会丢。

---

## 3. 目录结构

```
ESP32_Assistant_IDF/
├── CMakeLists.txt              顶层工程定义（CMake >= 3.22，EXTRA_COMPONENT_DIRS）
├── partitions.csv              分区表（必须是纯 ASCII，见 §9.1）
├── sdkconfig.defaults          构建默认配置（PSRAM/Flash/BLE/日志/栈大小…）
├── sdkconfig                   实际生效配置（构建时自动生成，可提交也可忽略）
│
├── main/
│   ├── CMakeLists.txt
│   └── main.c                  应用入口：分 9 步初始化并创建各任务
│
├── components/
│   ├── bsp/                    板级驱动
│   │   ├── bsp_display.c       RLCD(ST7305)：esp_lcd_panel_io_spi、初始化序列、帧缓冲、像素映射
│   │   ├── bsp_lvgl.c          LVGL 移植层：RGB565+FULL 显示驱动、渲染任务、互斥锁
│   │   ├── bsp_text.c          备用文字渲染器（绕开 LVGL 混合路径，见 §7.1）
│   │   ├── include/bsp_display.h  ★ 帧缓冲映射与极性的唯一权威说明 ★
│   │   ├── include/bsp_lvgl.h  LVGL 移植层接口与任务参数
│   │   ├── bsp_i2c.c           I2C0 主机总线
│   │   ├── bsp_shtc3.c         温湿度传感器
│   │   ├── bsp_rtc.c           PCF85063 实时时钟
│   │   ├── bsp_battery.c       ADC 电池电压
│   │   ├── bsp_button.c        KEY / BOOT 按键
│   │   └── Kconfig.projbuild   显示相关开关（自检模式、行序修正）
│   │
│   ├── app_core/               服务层
│   │   ├── app_state.c         状态中枢（互斥锁保护，UI 的唯一数据源）
│   │   ├── net_config.c        NVS 配置读写
│   │   ├── net_services.c      Wi-Fi / SNTP / BLE
│   │   ├── weather_client.c    和风天气拉取与解析（依赖 cJSON）
│   │   ├── lunar.c             公历→农历换算 + 节日表（1901-2099 查表）
│   │   ├── mqtt_client.c       极简 MQTT 3.1.1 客户端（多主题订阅 + QoS 1 发布）
│   │   ├── electricity.c       电费订阅任务：MQTT → JSON → app_state
│   │   ├── web_server.c        内置网页：OTA / 日程导入导出 / SD 文件 / 日志 / 状态（§17）
│   │   ├── ical.c              设备端 .ics 解析 + RRULE 子集展开（SD → 日程，可被网页按钮调用）
│   │   ├── json_mem.c          cJSON 分配器改到 PSRAM（日程导入导出不再吃光内部 RAM）
│   │   ├── log_capture.c       esp_log 旁路：日志抄进 PSRAM 环形缓冲
│   │   ├── sd_log.c            运行日志落 SD 卡（8KB 流缓冲 + 256KB 轮转 2 份）
│   │   ├── web_assets.c        gzip 后的页面（tools/build_web.py 生成，勿手改）
│   │   └── scheduler.c         日程存储与查询（NVS 分区 sched2，旧 sched 一次性迁移）
│   │
│   ├── ui/                     LVGL 界面
│   │   ├── ui.c                界面生命周期与 1Hz 刷新调度
│   │   ├── ui_theme.c          配色/字高/间距常量与公共样式
│   │   ├── view_clock.c        左上区：时间 + 今日天气 + 温湿度 + 电费
│   │   ├── view_status.c       顶部通知栏：电池内百分比/图标/服务灯，全部靠左
│   │   ├── view_schedule.c     右栏：周条 + 节日横幅 + 日程卡片
│   │   ├── icons.c             单色图标（tools/build_icons.py 生成）
│   │   └── fonts/              点阵字体（tools/build_fonts.py 生成）
│   │
│   ├── lvgl/
│   │   ├── CMakeLists.txt      只做组件注册 + 指定 lv_conf.h 位置
│   │   ├── lv_conf.h           ★ 全工程唯一的 LVGL 配置 ★
│   │   └── lvgl/               上游 LVGL v9.3 源码（vendored，勿改）
│   │
│   └── json/                   cJSON（vendored）
│       ├── CMakeLists.txt
│       ├── cJSON.c / cJSON.h
│       └── cJSON_Utils.c / cJSON_Utils.h
│
├── web/
│   └── index.html              内置网页源码（单文件，无外部依赖）
├── tools/                      开发期脚本（不参与构建）
│   ├── build_fonts.py          生成 LVGL 点阵中文字体
│   ├── build_icons.py          生成单色图标
│   ├── check_against_official.py  ★ 与微雪官方 09 示例逐项对照
│   │                              （24 条初始化命令 + 穷举 120000 像素的位序 + 极性 + 刷屏时序）
│   ├── check_pixel_map.py      穷举校验帧缓冲映射是否仍是双射（改公式后必跑）
│   ├── check_cell_bits.py      位序/极性核对，并证明与 rtt 写法是"转置+镜像"关系
│   ├── check_font_decode.py    ★ 重放 LVGL 1bpp 解码器，逐像素核对字形形状
│   ├── check_layout.py         排版自检（文案改动后建议跑）
│   ├── check_build_stamp.py    算出编译时刻对应的"版本戳"图案（自检图案 8）
│   ├── capture_boot_log.py     抓一次启动日志并高亮版本/显示/错误行
│   ├── check_font_layout.py    核对字模的 box/ofs 是否符合 LVGL 摆放公式
│   ├── check_font_coverage.py  核对 UI 文案用到的字，字体里是否都有字形
│   ├── lunar.py                农历换算（lunar.c 的 Python 镜像）+ 已知节日自检
│   ├── measure_font_strokes.py 量化 1bpp 字模的断笔率，用于选栅格化策略
│   ├── sim_pipeline.py         显示管线仿真（阈值/映射离线复现）
│   ├── fb_to_png.py            把串口 dump 的帧缓冲还原成 PNG
│   ├── match_photo.py          把实拍照片与预期图案做相似度匹配
│   ├── preview_ui.py           用矢量字体生成近似界面预览
│   └── preview_lvgl.py         用真实字模和 LVGL 坐标公式生成预览（docs/ui_preview_lvgl.png）
│
├── docs/                       预览图与说明
└── _archive/                   （旧工程目录里）PlatformIO 时代的配置文件
```

### 3.1 关于 `lv_conf.h` 只有一份

**位置：`components/lvgl/lv_conf.h`**，全工程唯一。

LVGL 的 `src/lv_conf_internal.h` 按这个顺序找配置：

1. 定义了 `LV_CONF_PATH` → 用它
2. `__has_include("lv_conf.h")` 命中 → 用那个
3. 否则回退 `"../../lv_conf.h"`

要让第 2 条稳定命中同一份文件，`lv_conf.h` 必须位于
`components/lvgl/`（即 `lvgl/` 的上一级）——`components/lvgl/CMakeLists.txt`
把该目录放进了 `INCLUDE_DIRS`。

> **历史教训**：早期把它同时放在工程根目录和 LVGL 源码目录下，
> 靠 `tools/sync_lv_conf.ps1` 手工同步两份。改配置时经常只改一边，
> 表现为"配置改了不生效"，是本工程最难查的一类问题。
> 现在只有一份，同步脚本已删除。

### 3.2 关于 `cJSON` 为什么在工程里

ESP-IDF 5.x 自带 `json` 组件（内部就是 cJSON），但 **IDF 6.1 已将其移除**，
源码也不再随框架分发。本工程需要解析和风天气的 JSON 响应，因此把 cJSON
作为 vendored 组件放进 `components/json/`：

- 离线可构建，不依赖 IDF Component Manager 联网拉取
- 版本固定，构建可复现

只保留运行必需的 4 个文件，测试/模糊测试/构建样例均已剔除。

### 3.3 组件 CMakeLists 的硬约束

IDF 在解析组件依赖时会以**脚本模式**重复 `include()` 各组件
`CMakeLists.txt`。该模式下 `idf_component_register` 被替换成空宏，而
`target_compile_definitions` / `include_directories` / `target_include_directories`
这些**真实 CMake 命令仍会执行**，直接报：

```
target_compile_definitions command is not scriptable
include_directories command is not scriptable
```

**结论：组件 CMakeLists 里只能用 `idf_component_register()` 传参。**
需要额外 include 路径时用 `INCLUDE_DIRS` / `PRIV_INCLUDE_DIRS`。

## 4. 构建与烧录

### 4.1 环境准备

本工程用**原生 ESP-IDF v6.1**，不需要 PlatformIO。

```powershell
# 每次新开终端先激活 IDF 环境（按你机器上的实际路径）
. C:\Espressif\tools\Microsoft.v6.1.PowerShell_profile.ps1

# 验证
idf.py --version         # 应输出 ESP-IDF v6.1
```

> 中文 Windows 下 `idf.py` 会提示 *"Your environment is not configured to
> handle Unicode characters"*，这是控制台代码页问题，不影响构建。
> 想消除它可设置 `$env:PYTHONUTF8='1'`，或用 `chcp 65001`。

所需工具链（CMake / Ninja / xtensa-esp-elf / 各驱动）由 EIM 安装器一并装好，
已在 `C:\Espressif\tools` 下。本工程要求的 CMake 最低版本是 **3.22**
（IDF 6.1 的硬性要求，IDF 5.x 是 3.16）。

### 4.2 编译

```powershell
idf.py build
```

首次构建会：
1. 生成 `sdkconfig`（以 `sdkconfig.defaults` 为默认值）
2. 用 `partitions.csv` 生成分区表
3. 编译所有组件并链接

产物在 `build/` 下：`esp32_rlcd_assistant.bin`、`bootloader/bootloader.bin`、
`partition_table/partition-table.bin`。

### 4.3 烧录 / 监视

```powershell
idf.py -p COM16 flash monitor      # 烧录并打开串口监视器
# 退出监视器：Ctrl + ]
```

只烧录不监视：

```powershell
idf.py -p COM16 flash
```

> **端口被占用**：如果 IDE 的串口终端还开着，`flash` 会报
> `Could not open COMxx, the port is busy`。先关掉终端或断开监视器。

### 4.4 全量擦除（分区表改动后建议做一次）

```powershell
idf.py -p COM16 erase-flash
idf.py -p COM16 flash
```

> **例外：`sched` → `sched2` 这次分区调整不需要擦除。** 旧 `sched` 分区原地保留，
> 新固件首次启动会自动把 194 条日程复制到 `sched2`（见 §2「Micro SD 文件存储」）。
> `erase-flash` 会连旧分区一起清掉，反而丢失日程；升级请直接 `flash`。

`sdkconfig` 变更后若行为异常，也可以先 `idf.py fullclean` 再构建，
排除增量编译的缓存干扰。

### 4.5 首次上电前必须做的配置

Wi-Fi 凭据与和风天气密钥通过 **menuconfig** 配置（也是编译期默认值）：

```powershell
idf.py menuconfig
# → 天气/时钟/日程助手 配置
#    → Wi-Fi 凭据 → Wi-Fi SSID / Wi-Fi 密码
#    → 和风天气  → API Key / API Host / LocationID / 城市名
```

也可以用 NVS 在运行期覆盖（见 §5.4）。

## 5. 和风天气配置详解

### 5.1 拿凭据

1. 注册 [和风天气控制台](https://console.qweather.com)
2. **项目管理 → 创建项目 → 添加凭据**，认证方式选 **API KEY**，记下 Key
3. **设置** 页面查看你的 **API Host**，形如 `abcdefg.re.qweatherapi.com`
4. **项目管理** 里能看到凭据 ID；城市编号（LocationID）可查
   [常见城市列表](https://dev.qweather.com/docs/resource/location-list/)

### 5.2 本工程调用的接口

**和风已把 Web API 迁到 v1**（旧的 `/v7/...` 城市版接口在逐步下线），
本工程用的是当前这套（`GET`，路径参数是**经纬度**）：

| 用途 | 请求 | 文档 |
|---|---|---|
| 城市编号 → 坐标（仅当配的是 LocationID，结果缓存） | `/geo/v2/city/lookup?location={ID}` | GeoAPI |
| 实时天气 | `/weather/v1/current/{lat}/{lon}?lang=zh` | 天气预报 → GET实时天气 |
| 每日预报 | `/weather/v1/daily/{lat}/{lon}?days=3&lang=zh` | 天气预报 → GET每日天气预报 |
| 生效中的预警 | `/weatheralert/v1/current/{lat}/{lon}?lang=zh` | 预警 → GET实时天气预警 |

对照 <https://dev.qweather.com/docs/api/weather/>：
接口分两套 —— **指定经纬度**（上方这组，`weather-current` /
`weather-daily-forecast`）与 **城市版**（`weather-now-webapi-v7` 等，
路径里带 `-webapi-v7` 后缀，属旧版）。本工程用经纬度那套。

鉴权用请求头 `X-QW-Api-Key: <key>`。

#### 城市名的来源（界面左上角显示）

界面上的城市名**优先取服务端认定的地名**，而不是配置里写死的：

```
/geo/v2/city/lookup?location=101280703
  -> location[0].name = "金湾"   ← 显示这个
     location[0].adm2 = "珠海"
     location[0].adm1 = "广东省"
```

好处：配置填错时界面会**自动纠正**，不会出现"显示珠海、数据是东莞"
（这个情况真实发生过）。配置值只作为**还没拉到天气时的回退**，
由 `weather_client_init()` 调用 `app_state_set_city()` 预置。

⚠ 换城市后记得**重跑一次字体生成**：

```bash
python tools/build_fonts.py
```

因为城市名属于"运行时才确定内容的中文"，字形由
`tools/build_fonts.py` 的 `ui_dynamic_chars()` 从 `sdkconfig` /
`net_config.h` 里**自动抽出来**。不重跑就可能缺字（显示成方框）——
实测加入"金湾/珠海"时缺 `湾`、`珠`、`省`、`莞` 四个字。
重新生成后还要把 `assets/fonts/cn_11.bin`、`cn_14.bin`、`cn_16.bin`、`cn_18b.bin`
通过网页「SD 卡大文件」上传覆盖，否则设备仍使用旧字库。

> **⚠ 三个已经踩过的坑（都表现为"界面一直等待天气数据"）**
>
> 1. **配置的 host 带 `https://`**
>    控制台上显示的 API Host 是域名形式（`abcxyz.qweatherapi.com`），
>    但复制时很容易连 `https://` 一起粘进来。旧代码无条件再拼一个
>    `https://`，于是出现 `https://https://...`，DNS 把 `https` 当主机名，
>    全程静默失败。现在 `host_without_scheme()` 会先剥掉 scheme，两种填法都行；
>    启动日志里的 `HTTP 客户端就绪 (host=...)` 会打印最终主机名，配错一眼可见。
>
> 2. **响应是 gzip，必须解压**
>    官方文档写明「API 均使用 Gzip 压缩」。而 **ESP-IDF 6.1 的
>    `esp_http_client` 已完全不含 gzip 处理**（`disable_auto_decompress`
>    选项在本版已删除，组件里也搜不到 `accept-encoding`）。
>    不解压的症状是 **HTTP 200、证书也验过，但 cJSON 解析失败**，
>    看起来像网络问题。现在自己发 `Accept-Encoding: gzip`，
>    并用 ROM 里的 miniz（`tinfl_decompress_mem_to_mem`）按魔数
>    `1F 8B` 判定后解压 —— 不用额外组件、不占 Flash。
>
> 3. **经纬度是两段路径参数**
>    `/weather/v1/current/{lat}/{lon}` 不能写成 `/current/23.05,113.75`，
>    那样直接 404。日志里只看得到 404，很容易误判成"接口没了/没权限"。
>
> 另外 v1 的字段形态与 v7 差别很大，解析时都要注意：
> 温度是对象 `{"value":24.55,"unit":"°C"}`；**湿度是 0~1 的小数**（要 ×100）；
> 天气现象在 `condition.text/code`；每日预报**没有 `fxDate`**，
> 日期要从 `forecastStartTime` 的 ISO 串里切。
> 代码里对 v7 的扁平字段做了兼容回退，接口再动一次也不会整体失效。

| 用途 | 路径 |
|---|---|
| 实时天气 | `GET {host}/v7/weather/now?location={loc}&lang=zh` |
| 今日天气摘要 | `GET {host}/v7/weather/3d?location={loc}&lang=zh` |
| 天气预警 | `GET {host}/v7/warning/now?location={loc}&lang=zh` |

鉴权用请求头 `X-QW-Api-Key: <你的 Key>`。

### 5.3 关于 JWT 认证

和风推荐用 **JWT（Ed25519 签名）** 替代 API KEY，更安全，但需要在设备上实现
Ed25519 签名（mbedTLS 默认不提供，得引入一个精简实现）。

本工程**默认走 API KEY**，理由是开箱可用、代码量小。预留的改造点：

- `weather_client.c` 中 `esp_http_client_set_header(s_client, "X-QW-Api-Key", ...)`
  这一行改成 `Authorization: Bearer <jwt>`
- HTTP 客户端目前已启用 `keep_alive_enable`，JWT 需要按有效期（最长 24h）
  重建 token，可在 `weather_client_refresh()` 入口做检查

> 和风官方公告：**2027-01-01 起会限制 API KEY 认证的每日请求数**。
> 长期使用建议改成 JWT。当前 30 分钟一次的刷新频率（48 次/天）远低于免费额度。

### 5.4 刷新策略

- 默认 **30 分钟**一次（`CONFIG_APP_WEATHER_INTERVAL_MIN`），约 48 次/天
- 双击 KEY 键可立即手动刷新
- 未联网或系统时间未同步时**不会发请求**（TLS 证书校验需要正确时间）
- 请求失败**保留上一次数据**，只在状态栏底行提示

---

## 6. 任务与数据流

### 6.1 FreeRTOS 任务

| 任务 | 核 | 优先级 | 栈 | 职责 |
|---|---|---|---|---|
| `main` (`app_main`) | 0 | 1 | 6KB | 初始化 + 创建其它任务，随后退出 |
| `lvgl` | **1** | 5 | **32KB** | 跑 `lv_timer_handler()`，驱动全部渲染（LVGL v9 调用链深，栈必须给足）|
| `sensors` | 0 | 4 | 4KB | 每 10s 读 SHTC3，每 30s 采电池 |
| `net_ops` | 0 | 4 | 8KB | 首次 + 定时拉天气、每 6h 重新校时 |
| `elec` | 0 | 3 | 8KB | MQTT 定时报告订阅 + command/response 主动查询，断线退避重连 |
| `btn_scan` | 0 | 4 | 2.5KB | 5ms 轮询消抖，识别单击/双击/长按 |

Wi-Fi / SNTP / BLE 的回调运行在 ESP-IDF 自己的事件任务里，不占用户任务。

### 6.2 为什么要「状态中枢」

三个执行单元（传感器、网络、UI）在不同核心上，不能互相直接操作数据：

```
   sensors ─┐                    ┌─→ view_clock
   net_ops ─┼─→ app_state ───────┼─→ view_status
   (写)     │   (互斥锁+快照)     │   (只读快照)
            │                    └─→ view_schedule
   btn_scan ┘
```

- **写入方**：`app_state_lock()` → 改字段 → `app_state_unlock()`
- **读取方**：`app_state_snapshot()` 拿一份完整拷贝，不持锁做 IO

这样既避免了跨线程碰 LVGL 对象，也不会读到「半更新」的数据。

### 6.3 刷新节流（重要）

RLCD 是**整屏刷新**器件，每次刷新要把 15000 字节推给屏幕（10MHz SPB 约 12ms）。
所以做了三层节流：

1. **视图级**：每个文本控件都有缓存，内容没变就不调 `lv_label_set_text()`
2. **面板级**：时钟只在分钟变化时更新（不是每秒）
3. **数据级**：`app_state` 的 `redraw_serial` 变化才触发全屏重绘

> **2026-10-20 起改成 `LV_DISPLAY_RENDER_MODE_PARTIAL`**：绘制缓冲从
> 2×240KB（PSRAM，全屏）缩到 2×32KB（内部 RAM，40 行），LVGL 只渲染脏区。
> 真机实测每帧渲染 107ms → 6ms，平均主频 162 → 128 MHz（详见
> `docs/power_plan.md` §9.18）。面板那侧仍是整帧发送（15KB），
> 局部窗口写留作下一步。
>
> 二值化用的是**硬阈值**（luma < 128 出墨），不是抖动 —— 原因见 §7.2。

---

## 7. 界面实现要点

### 7.1 单色屏的渲染链路（与官方 09_LVGL_V9_Test 同一条）

```
LVGL RGB565 绘制缓冲 (内部 RAM, 2 x 32KB, LV_DISPLAY_RENDER_MODE_PARTIAL)
        │  flush_cb（整屏一次）
        ▼
逐像素读 RGB565 → 与 0x8000 比较 → 黑 / 白
        │  bsp_display_put_pixel()
        ▼
1bpp 面板帧缓冲（内部 RAM, 15KB, 每字节 2 列 x 4 行）
        │  bsp_display_flush()
        ▼
2Ah/2Bh 地址窗口 → 2Ch → 15000 字节 SPI @10MHz（约 12ms）
```

**为什么用 RGB565 而不是 L8**：官方示例（同一块面板上"确认能正常显示文字"
的配置）用的是 RGB565 + FULL。本工程原先用 L8，而 L8 恰好是 LVGL 里的小众
格式，也是"文字花屏"排查期间最难排除的变量之一。与权威配置对齐，
比省 120KB 绘制内存重要得多。

**为什么不加抖动、为什么用硬阈值**：见 §7.2。判据与官方一致 ——
官方是 `(*buffer < 0x7fff) ? ColorBlack : ColorWhite`，本工程取高字节
与 128 比较（0x7fff → 高字节 0x7F，0x8000 → 0x80，取 0x8000 使判据严格
是"前半为黑"）。

> **本次显示层重构做了什么**（不再是"逐条对齐注释"，而是结构上就是同一套）
>
> | 维度 | 重构前 | 现在 |
> |---|---|---|
> | 传输层 | 手写 `spi_bus_add_device` + `pre_cb` 翻 DC | `esp_lcd_panel_io_spi`（与官方构造函数同套） |
> | 位序 | rtt 的等价写法（列优先 + 位序镜像） | 官方 `InitLandscapeLUT()` 原式 |
> | 位极性 | 代码里 1=黑，与头文件/README 声明相反 | 位 1 = 白、位 0 = 黑（与官方 `RLCD_SetPixel` 一致）|
> | `clear()` | 填值与上述极性**互相矛盾**（白底画不上墨）| 黑 = 0x00、白 = 0xFF（与官方 `RLCD_ColorClear` 一致）|
> | 绘制格式 | L8 + FULL | **RGB565 + FULL**（与官方一致）|
> | `B8h(PNLSET)` | 被改成 0x01 | 回到官方值 **0x29** |
> | `C4h` | 0x69 | 官方 09 示例值 **0x4B** |
> | 调试探针 | 十几个 Kconfig 开关 + 大段探针代码 | 全部删除，只留自检图案 |
>
> 一致性由 `tools/check_against_official.py` 机器核对：**24 条初始化命令
> 逐条相等、120000 个像素的 (字节下标, 位掩码) 逐点相等、极性与刷屏时序相同**。

### 7.1.1 与官方 Demo 的对照基线

**基线是 `02_ESP-IDF/09_LVGL_V9_Test/`，不是 `10_FactoryProgram/`。**

两份官方示例的显示驱动内核（初始化序列 / 位序公式 / 极性）完全一致，
选 09 是因为：

1. 它是微雪唯一用 **LVGL v9** 的示例，与本工程的 LVGL v9.3 同大版本
   （10_FactoryProgram 是 LVGL v8，`lv_disp_drv_t` 那套 API 在 v9 已删除）；
2. 它是唯一做了 **16bpp → 1bpp 阈值量化**的示例，正是本工程要做的事。

09 与 10 在显示上的差别只有两处，本工程按 09：`C4h` 从 0x41 改成 0x4B、
去掉 D6h 后那个多余的延时。

```powershell
python tools/check_against_official.py        # 有差异返回 1
python tools/check_against_official.py -v     # 打印全部 24 条命令
```


### 7.2 配色经验

- 正文一律**纯黑**，不用灰
- **11~12px 的小字绝对不能用抖动灰** —— 网点会把笔画吃掉，实测糊成一团
- 灰色只用于 ≥14px 的分隔线和较大元素
- 层级差异靠**字号**（56 / 18 / 16 / 14 / 12 / 11）体现，而不是靠灰度

> 驱动侧的二值化因此是**硬阈值**（`luma < 128` 出墨，见 `bsp_display.c` 的
> `LUMA_INK_THRESHOLD`），与官方 Demo 的 `*buffer < 0x7fff` 同源。
> 曾经配过一个 `CONFIG_RLCD_DITHER` 开关做 8x8 Bayer 抖动，重构时删掉了 ——
> 本界面几乎全是文字和线条，抖动只会伤可读性；要看抖动效果请用
> `tools/sim_pipeline.py` 在电脑上对比，不必再引入一个板上开关。

### 7.3 字体与图标为什么是「生成」的

LVGL 自带字体要么太大（思源黑体全集），要么没有中文（Montserrat），
所以中文字形全部由脚本生成：

- `tools/build_fonts.py` 用 Pillow 把微软雅黑栅格化成 LVGL v9 的
  `lv_font_fmt_txt_dsc_t` 结构（1bpp / PLAIN / 稀疏 cmap）
- `cn_12` 与时钟数字字体编入固件；`cn_11/14/16/18b` 同时导出为 `assets/fonts/*.bin`，
  通过文件接口上传到 `/sdcard/data/`。`ui_fonts_init()` 开机一次性读入 PSRAM并调用
  `lv_binfont_create_from_buffer()`，加载后不再访问 SD；缺失或校验失败的字号回退到 `cn_12`。
  这套方案减少约 646 KiB 固件，四套字体加载合计约 1 秒。
- `boot_trace.c` 记录启动阶段耗时；LVGL 就绪后 `ui_boot_progress.c` 用内置 `cn_12`
  显示自检日志。NVS、SD 挂载、日程、RLCD 先记录后展示，每套字体逐行显示
  `OK` 或 `回退 cn_12` 及单步耗时。随后继续显示 Wi-Fi、BLE、MQTT、和风天气、
  NTP 和网页服务的初始化及实际连接/同步结果；全部就绪或等待 45 秒后停留 1.5 秒，
  先整屏刷白，再加载后台已创建的主界面，避免日志与界面叠加。
- `tools/build_icons.py` 把 ASCII 像素画编译成 `LV_COLOR_FORMAT_A8` 位图

#### 7.3.1 常用字字库（GB2312 一级，3755 字）

早期字库是"每加一处文案就补几个字"攒出来的（最终 391 字形），
后果是**任何运行时才出现的中文都可能变成方框**：

- 新课表的课程名（实测漏了 47 个字，全部课程名与教室名变方框）
- 新城市的名字（改用"金湾"时漏了 `湾` `珠` `省` `莞`）
- 和风返回的天气现象、预警标题、地名

每次都要"发现方框 → 补字 → 重新生成"，而 `check_font_coverage.py`
那种"扫源码里的中文字面量"的做法**永远看不到运行时才确定内容的字符串**。

现在改为一次性收录 **GB2312 一级字（3755 字）**：

| 字号 | 字形数 | 点阵 |
|---|---|---|
| cn_11 | 3891 | 76 KB |
| cn_12 | 3891 | 84 KB |
| cn_14 | 3891 | 98 KB |
| cn_16 | 3891 | 114 KB |
| cn_18b | 3891 | 190 KB |
| cn_digits_56 | **15** | 3 KB |
| **合计** | | **≈ 553 KB** |

现代汉语文本覆盖率 99% 以上，课表 / 城市 / 天气文案都不再需要预先知道内容。

**为什么用 GB2312 一级字**：它可以用 Python 原生 `gb2312` 编解码
**确定性生成**（`gb2312_level1()`），不需要联网下载字表文件，
可重复、可审计、可进版本库。实测抽查 198 个字，微软雅黑零缺字。

**字符集是"并集"，不是"替换"** —— 一级字只有汉字，不含标点与少量非一级字，
直接替换会丢字。实测会丢：

```
PUNCT    °℃℉％·—…、。，！？：；（）【】《》""''／
SYMBOLS  ↑↓←→±×÷≈≤≥
CJK_UI   圳 霰 霾 飓
课表      Ⅱ Ⅲ（罗马数字）
```

所以最终字符集 = `GB2312 一级 ∪ CJK_UI ∪ PUNCT ∪ SYMBOLS ∪ 运行时动态字`，
只增不减，零回归风险。

#### 7.3.2 时钟字体单独瘦身（省 116 KB）

56px 的时钟字体原来跟着走全字符集，白占了 **274 个中文字形** ——
而时钟只画 `"08:42"` 这种字符串加一个 `°`。

现在给字体加了"字符集模式"（`FONT_CHARSET_MODE`），时钟字体只收
`CLOCK_CHARSET = "0123456789:°APM"`（15 字形）：

| | 之前 | 现在 |
|---|---|---|
| cn_digits_56 | 391 字形 / 807 KB 源码 | **15 字形 / 23 KB 源码** |

**注意**：`check_font_coverage.py` 原来算的是"所有字体字符集的交集"，
即要求每个字在**每一支**字体里都有。这在概念上就是错的（不同字号服务不同
控件），时钟字体一瘦身就会让所有 UI 文案误报缺字。现已改为**按用途分组**：
通用文字字体查 UI 文案覆盖，时钟字体查 `CLOCK_CHARSET` 覆盖。

### 7.3.0b 1bpp 字体的硬约束：box_w 必须是 8 的倍数（重要）

**这是本项目最贵的一个坑**：字库生成器一度产出"首行正常、往下逐行错位成
横条纹"的字形，照片上表现为**有的字清楚、有的是横条纹**，极易误判成
"缺字""某个字号有问题"或"LVGL 渲染坏了"。

根因在 LVGL 的 1bpp PLAIN 解码器（`lv_font_fmt_txt.c`）：

```c
for (y = 0; y < box_h; y++) {
    uint16_t line_rem = stride_in != 0 ? stride_in : box_w;
    for (x = 0; x < box_w; x++, i++) {
        i &= 0x7;
        out[x] = (*bitmap_in) & (0x80 >> i) ? 0xff : 0x00;
        if (i == 7) { line_rem--; bitmap_in++; }
    }
    if (stride_in) { i = 0; bitmap_in += line_rem; }   /* 行末重置 */
}
```

两个事实合起来决定了一切：

1. **每行结束都会把位指针归零**（`i = 0`）。1bpp 下 LVGL **没有**
   "行间连续位流"这种模式。
2. 行末"跳转"量 `line_rem` 是**按字节递减**的，但 `stride != 0` 时它的
   初值来自 `LV_ROUND_UP(box_w, stride)` —— 单位是**像素**。两者对不上。

于是只有一种配置能让每行恰好吃掉整数个字节：

| 配置 | 结果 |
|---|---|
| **box_w 是 8 的倍数 + `stride = 0`** | 每行消费 `box_w/8` 字节、指针正好落在下一行首 → ✔ |
| box_w 不是 8 的倍数（连续位流打包） | 第 k 行从上一行遗留的 bit 偏移开始，每行漂 `box_w % 8` 位 → 横条纹 |
| 改成 `stride = 1` | `stride_in = box_w`（像素）却按此做**字节**跳转 → 跳过 `box_w - box_w/8` 字节，读到别的字形甚至越界 |

所以生成器把 `box_w` **补齐到 8 的倍数**（右侧多出的列透明），
`ofs_x` 仍用真实 x0，因此字形位置与字距都不变。

> 定位手段：`python tools/check_font_decode.py --all`
> 它把上面那段循环**逐字重放**，用真实字体数据在电脑上解出每个字形，
> 再和 Pillow 的栅格化结果**逐像素**比对。当前 6 支字体 × 310 字形
> 全部 0 差异。改生成器后**必须**跑它 —— 只看"能不能编译"会再次翻车。
>
> ⚠ 这个检查器自己也被写错过一次（漏了 C 循环里的 `i++`，
> 结果"证明"了字体有问题）。所以它现在把 `i` 的递增位置写在注释里，
> 并支持 `--show N` 把不一致的字形并排打印出来**用眼睛确认**，
> 不要只看退出码。

### 7.3.0 小字汉字的栅格化策略（改这里要跑测量）

1bpp 屏上小字号汉字最典型的故障不是"糊"，而是**笔画整条消失**：

> 11~12px 的横画只有 1 像素高，其灰度峰值往往只有 60~100。
> 直接从 TTF 灰度按 `>=128` 二值化会把它判没，字形中间出现**整行空白**，
> 屏幕上看起来就是"字被横切成几截"——正是之前照片里那种横条纹。
> 而这个现象在编译、烧录、运行日志里**没有任何提示**。

所以栅格化先按 **3 倍**渲染、再用 `BOX`（面积平均）降采样、阈值取 **64**。
降采样是"按覆盖率计数"，细横画不会被判丢。客观指标（`tools/measure_font_strokes.py`）：

| 策略 | 11px | 12px | 14px | 16px |
|---|---|---|---|---|
| 旧：1x + 阈值 128 | 3 个字断笔 | 4 个字断笔 | 1 个字断笔 | 2 个字断笔 |
| 现：**3x BOX + 阈值 64** | **0** | **0** | **0** | **0** |

"断笔"的判据是**字形中间出现整行空白**（上下都有墨、自己全空）。
代价是笔画更饱满、墨量约 +35%——在反射屏上反而更易读。

![字号栅格化对比](docs/font_raster_compare.png)

改 `tools/build_fonts.py` 里的 `SUPERSAMPLE` / `BINARIZE_THRESHOLD` 之后，
**必须**跑一次：

```powershell
python tools/measure_font_strokes.py --check    # 四个字号都应 0 断笔
python tools/check_font_layout.py               # box/ofs 仍符合 LVGL 公式
```

改文案后如果出现方块（缺字），按下面步骤补字：

```powershell
# 0. 先问脚本缺哪些字（不用等上板才发现）
python tools/check_font_coverage.py
# 1. 在 tools/build_fonts.py 的 CJK_UI 字符串里补上它列出的字
# 2. 重新生成
python tools/build_fonts.py
# 3. 重新编译
idf.py build
```

> **⚠ 覆盖检查器自己盲了两次 —— 这才是真正的坑**
>
> 缺字之所以能一路混到屏幕上，是因为检查器**两次**都漏检了。形态不同，
> 根因是同一个：**只检查了"字面量直接出现在控件调用里"的文案**。
>
> | 漏检的写法 | 例子 | 后果 |
> |---|---|---|
> | 用 `snprintf` / `strncat` **拼**出来 | 页脚 `"  ·  等待天气数据"` | `等/数/据` 变方框 |
> | 经本工程的包装函数 `set_cached()` 传入 | 右栏 `"KEY 查看明日 · 双击刷新"` | `查看/双击/刷新` 变方框 |
>
> 第二种尤其隐蔽：文案是作为**实参**给 `set_cached` 的，而函数体内只是
> `lv_label_set_text(lbl, cache)` —— `cache` 是变量，所以光扫
> `lv_label_set_text` **永远扫不到**这些字符串，哪怕它们就在同一个文件里。
>
> 现在 `RENDER_CALLS` 同时收录：控件调用 + 本工程自己的写文案包装函数 +
> 拼装类调用（`snprintf`/`strncat`/…），并保留 `ESP_LOGx` 区间过滤，
> 以免把只进串口的中文算进来。另外加了一条**生成器侧自检**：
> 编译出来的字体必须真的包含 `CJK_UI` 声明要收的每一个字，
> 否则"改了 CJK_UI 但忘了重新生成"会静默通过。
>
> 宁可多收几个字形（每个约 30 字节），也不要漏检 —— 漏检的代价是
> 多烧一轮固件、靠肉眼在照片里找方框。当前检查覆盖 **64 个**非 ASCII 字符
> （修好之前只看得到 45 个，再之前只看得到 10 个）。

`check_font_coverage.py` 会把 `components/ui` 与 `main` 里**真正传给 LVGL
文本控件**的字符串抽出来（`ui_create_label` / `lv_label_set_text` 等，
并跳过 `ESP_LOGx` 的调试日志 —— 那些字不会上屏），逐个字符对照字模。

### 7.3.1 字模的 ofs_x / ofs_y 坐标系（踩过的坑）

LVGL 摆放字形用的是（`components/lvgl/lvgl/src/draw/lv_draw_label.c:587`）：

```
letter_coords.x1 = pos.x + ofs_x
letter_coords.y1 = pos.y + (line_height - base_line) - box_h - ofs_y
```

其中 `line_height - base_line` 就是 ascent。要让字形顶边落在 Pillow 的
`bbox` 给出的 `y0`（相对 ascent 顶、y 向下），必须满足：

```
ofs_x = x0
ofs_y = ascent - box_h - y0
```

**不是 `ofs_y = y0`。** 两者只在 `y0 == 0` 时才相同。

> **历史问题**：`tools/build_fonts.py` 早期直接存了 `ofs_y = y0`
> （微软雅黑下是 4~6），于是**每个字形都整体下沉 4~6 像素**：
> 中文正文只占 16px 的行高，下沉 5px 已经很显眼（文字贴近格子底边、
> 上下留白不对称、和图标对不齐）。现在由
> `tools/check_font_layout.py` 按上面的公式逐个字形核对。

`check_font_layout.py` 检查四项：`line_height/base_line` 与字体 metrics 是否
一致、每个字形的 `box_w/box_h/ofs_x/ofs_y` 是否符合公式、点阵切片是否越界、
字形是否垂直溢出 `line_height`。

### 7.4 排版自检（改文案后建议跑一次）

`tools/preview_ui.py` 用微软雅黑近似，而真机跑的是位图字体，advance 宽度会有差异。
`tools/check_layout.py` 直接解析生成好的 `.c` 字模（`adv_w / 16` 就是像素宽度），
把界面里最紧的 50 处文本逐个核对：

```powershell
python tools/check_layout.py -v      # -v 打印每一项明细
```

它检查的项目包括：56px 时钟最大宽度、18px 温度的负值/三位数、
`已连接`/`充电中` 这类 16px 中文在 61px 状态格里是否放得下、
日程卡片标题在 91px 宽度下是否需要省略号（更长的课名由 `LV_LABEL_LONG_DOT` 处理，
脚本里标成"动态"不计失败）、周条 18px 单元格里的日期、横幅倒计时、
左上区预警行在 223px 内是否放得下等。

### 7.4.1 单行文本的省略号（踩过的坑）

`LV_LABEL_LONG_DOTS` 的触发条件是**「文本高度 > 控件高度」**（见
`lv_label.c` 的 `lv_label_refr_text()`），而不是「文本宽度 > 控件宽度」：

```c
if(size.y > lv_area_get_height(&txt_coords) && ...) { 打省略号 }
```

所以标签高度如果保持 `LV_SIZE_CONTENT`（跟着文本自动长），这个条件永远不成立：

1. 超宽标题**不显示省略号**，而是折成两行；
2. 标签自己长到两行高，**第二行正好画在下面那行文字上**——真机上
   「日程标题压住地点」的重叠现象就是这么来的（照片里 `复变函数与积分变换`
   的「分变换」正好叠在 `博文楼阶梯D409` 上）。

修法：`ui_create_label()` 里把高度钉死成一行
（`lv_obj_set_height(lbl, lv_font_get_line_height(font))`）。
控件高度 = 1 行、文本折行后 2 行 → 条件成立 → 省略号出现、标签仍是一行高。

本工程所有 label 都是单行的，所以这条规则放在公共工厂函数里。

> 改任何界面文案、或调整 `ui_theme.h` 里的几何常量后，请跑一次这个脚本。

### 7.5 图标格式说明

图标用 **A8**（每像素 1 字节的 alpha）而不是 A1。原因：LVGL v9 的软件图像
渲染器只对 A8 做了直接混合快路径（见 `draw/sw/lv_draw_sw_img.c` 中
`cf == LV_COLOR_FORMAT_A8` 的分支），A1 会走到未覆盖的路径。
代价是每个图标几百字节，20 个图标合计约 1.3 KB Flash，完全可接受。

**尺寸是规范化的，不再按内容裁剪**：

| 类别 | 画布 | 数量 |
|---|---|---|
| 状态栏 / 功能图标（`icon_*`） | **16x16** | 8 |
| 天气图标（`w_*`） | **22x22** | 12 |

这样做有两个理由：

1. 同一行并排的图标必须等高，否则视觉参差；
2. `ui_theme.h` 和本 README 都按 16x16 / 22x22 描述版式，
   而历史版本直接输出"内容裁剪后的尺寸"，实测天气图标高 11~18 像素不一，
   文档和实现对不上。

素材（ASCII 像素画）按"放在画布左上角"来画；**超出画布会直接报错**而不是
静默裁掉 —— 静默裁剪会让图标缺一块，而编译烧录都不报错。
（历史上 `w_storm` / `w_fog` 就各有一行 23 字符，超宽 1 像素。）

改动图标后重新生成并肉眼看一遍：

```powershell
python tools/build_icons.py
python tools/build_icons.py --contact docs/icons_overview.png   # 生成总览图
```

---

### 7.6 帧缓冲像素映射（重要）

ST7305 的帧缓冲是 **15000 字节装 400x300 = 120000 像素**，即 **每字节 8 个像素**。

**一个字节 = 一个"显示单元（cell）" = 2 个相邻像素列 x 4 个相邻像素行**：

```
bit7 bit6 | bit5 bit4 | bit3 bit2 | bit1 bit0
 顶右 顶左 |  2右  2左  |  3右  3左  |  底右 底左
```

两句话记住它：

1. **bit 越大越靠上**（bit7/6 是单元的最上面一行）；
2. **同一行内，左列占偶数位**（左列 → 偶位，右列 → 奇位）。

坐标换算就是官方 `InitLandscapeLUT()` 的原式（实现见 `bsp_display_cell_index()`）：

```
inv_y    = 299 - y              单元行序自底向上
byte_x   = x / 2                0..199     单元列
block_y  = inv_y / 4            0..74      单元行
local_x  = x % 2                单元内列
local_y  = inv_y % 4            单元内行（自底向上）
index    = byte_x * 75 + block_y          最大 14999  ✓
bit      = 7 - (local_y * 2 + local_x)    7..0
```

横向 400/2 = 200 个单元列、纵向 300/4 = 75 个单元行，共 200*75 = 15000 字节，
**双射且无重叠**。三个脚本可以离线核对：

```powershell
python tools/check_against_official.py   # 穷举 120000 像素，与官方 LUT 逐点比对
python tools/check_pixel_map.py          # 证明它自己仍是双射（无重叠、无越界）
python tools/check_cell_bits.py          # 位序/极性，以及与 rtt 写法的等价关系
```

> **为什么用官方原式，而不是那个"等价写法"**
>
> rtt-pkgs-st7305 的 `write_pix_raw()` 是这样写的：
>
> ```c
> /* m = x%2, n = y%4（自顶向下） */
> rt_uint8_t mask = 1 << (6 + m - n * 2);
> if (color) *pdata |= mask;      /* color==1 即黑色 → 置位 */
> ```
>
> 它配的是**列优先**索引 `index = (inv_y/4)*200 + x/2`，与官方的行优先
> 索引恰好互为**转置**（`T(i) = i % 75 * 200 + i / 75`），掩码则是同一个
> 字节里的**位序镜像**。再叠加两边相反的位极性（rtt: 置位 = 黑；
> 官方: 置位 = 白），同一物理像素最终写出的硬件状态完全相同。
>
> 也就是说：**这两个写法都对**，但中间的下标与位号都不一样。
> 混读代码时会得出"公式不一致"的错误结论，随手替换则会画出镜像/错位的画面。
> 本工程只保留官方这一种；等价关系的严格推导与逐位验证在
> `tools/check_cell_bits.py` 里，输出会打印 8 个 bit 的双向对照表。
>
> 单元几何（2 列 x 4 行）的旁证：官方 LUT 的 `h >> 2` 与 `x & 1`；
> rtt 头文件的 `PIXS_PER_ROW 2` / `PIXS_PER_COLUMN 12`（2bpp 下即 2x4）；
> 而 200x200 竖屏型号（Osptek YDP154H008）用的是 4 列 x 2 行，正好反证。

> **历史教训：为什么不能自己推导 stride**
> 早期版本把 `height_` 误当成"原生竖屏高 400"，于是 stride 算成 100、
> 最大索引 19999，**越界写 4999 字节**，踩坏紧邻的 FreeRTOS 内核数据。
> 表现为随机位置的 `LoadProhibited` / `InstrFetchProhibited` / Cache-MMU fault，
> 极难反查。
>
> 现在 `rlcd_pixel()` 与 `bsp_display_write_luma_row()` 都有硬边界保护：
> 索引 >= 15000 只打印一次错误并拒绝写入，**绝不越界**。
> 另外 Kconfig 里保留了 `RLCD_PIXEL_MAP_ROW_*` 开关，用来一次性确认单元行的
> **行序**（自底向上还是自顶向下）—— 两种写法都能渲染出"看起来正常"的
> 纯色图，只有上下不对称的内容才看得出来。

### 7.6.1 位极性：位 1 = 留白（白），位 0 = 出墨（黑）

面板是常白（NW）型，驱动序列里打开了反显（`INVON 21h`）。官方
`RLCD_SetPixel()` 的语义只有两行，本工程与它**完全一致**：

```c
if (color) *p &= ~mask;    /* color = 0x00 (ColorBlack) → 清位 = 黑 */
else       *p |=  mask;    /* color = 0xFF (ColorWhite) → 置位 = 白 */
```

```
帧缓冲里的位 = 1  →  该像素留白（反射底色，白）
帧缓冲里的位 = 0  →  该像素出墨（黑）
```

所以**帧缓冲全 0x00 = 全黑，全 0xFF = 全白**。
官方 `RLCD_ColorClear(ColorWhite)` 就是 `memset(buf, 0xFF, 15000)`，
本工程 `bsp_display_clear()` 的填值与之逐字相同（黑 = 0x00 / 白 = 0xFF）。

对上层的 API 语义统一成"1 = 墨点"，翻转集中在 `rlcd_pixel()` 与
`bsp_display_write_luma_row()` 两处，用 `RLCD_FB_INK_BIT` /
`RLCD_FB_PAPER_BIT` 表达，不要在别处写 0/1 字面量。

> **★ 这是本工程历史上最贵的一个坑，重构时才彻底消除**
>
> 旧版本的 `bsp_display_clear(白)` 填的是 `0x00`，而 `fb_plot(画墨)` 也是
> **清位** —— 两条路的极性恰好相反。于是：
>
> * 帧缓冲被 `clear(白)` 填成"全墨"，清屏后**屏幕全黑**；
> * 在它上面"画墨"是继续清位，**一个字节都改不动**；
> * 只有 LVGL 那条路（`write_luma_row`）因为位序也反了一次，
>   两个错误互相抵消，画面"看起来是正常的"。
>
> 结果就是：**所有自检图案（0/1/4/7/8）全部失效，而界面正常**，
> 排查时完全看不出问题在驱动里。
>
> 教训：极性只有一个方向是对的，**`clear()` 的填值必须与画点函数同源**。
> 现在两者都按官方约定写死，并由 `check_against_official.py` 机器核对
> （它会解析 `bsp_display_clear()` 的 memset 表达式，填值反了就报 FAIL）。

### 7.6.2 刷新率：`D8h(OSC)` 与 `B2h(FRCTRL)` 必须成对读

**实际 HPM 刷新率由这两个寄存器共同决定，看任何一个都推不出来。**
手册 8.2.3 给了配对表，8.2.23 给了 `OSCSW[2:0]` 的含义：

```
D8h 第 1 参数位域:  D7=OSCEN  D6=0  D5=OSCSW2  D4:D3=0  D2:D1=OSCSW[1:0]  D0=0
                    0x80 → OSCSW=000（51Hz 上限）
                    0xA6 → OSCSW=111（32Hz 上限）

配对表（B2h 的 HFRA = bit4）:
    OSCSW=000 (0x80) + HFRA=0 → 25.5 Hz      OSCSW=000 + HFRA=1 → 51 Hz
    OSCSW=111 (0xA6) + HFRA=0 → 16 Hz        OSCSW=111 + HFRA=1 → 32 Hz
```

本工程 `B2h = 0x02`（HFRA=0，与官方 09 示例相同），所以刷新率
**完全由 `D8h` 决定**：

| `D8h` | `B2h` | 实际 HPM | 现象 |
|---|---|---|---|
| `0xA6`（历史值，错）| 任意 | **16 Hz** | 明显闪烁、拖影，文字像被"涂抹" |
| `0x80`（现用，官方值）| `0x02` | **25.5 Hz** | 本板官方可用档位 |

> **这是最容易被误诊的一处**：16Hz 的拖影看起来和"像素映射公式写错"一模一样，
> 而它跟映射毫无关系。三者（微雪官方、ESPHome、xiaozhi-esp32 板级驱动）
> 都发 `0x80`，历史值 `0xA6` 是唯一一个不同的。
>
> 注意别再被注释骗：ESPHome 与本仓库参考的板级驱动都把这一段注释成 "51Hz"，
> 但按手册位域它们配的 `B2h` 都是 `HFRA=0`，实际是 25.5Hz。
> **位域为准，注释不算依据。**

### 7.7 调试用自检图案

`components/bsp/Kconfig.projbuild` 里有一个开关，**默认关闭**
（`sdkconfig.defaults` 与当前 `sdkconfig` 都是 `n`）：

```powershell
idf.py menuconfig
# → RLCD 显示 → 开机运行裸机显示自检
```

开启后，`app_main` 会在初始化屏幕后、构建界面之前，循环显示 9 张
**语义绝对明确**的图案（串口同步打印当前是哪一张），用于在显示异常时
判断问题出在映射、SPI 还是数据组织：

| 图案 | 内容 | 判读 |
|---|---|---|
| 0 | 左上角 100x100 出墨方块（走映射） | 应为正方形实心块 |
| 1 | 四边框 + 水平中线（走映射） | 应为规整边框 |
| 2 | 每 15 字节交替 墨/纸（不走映射） | 看条纹方向与间距 |
| 3 | 每 8 字节一组交替（不走映射） | 与图案 2 对照判断字节分组 |
| 4 | **白底 + 中央 200x100 黑方块** | **极性判据**：若成"黑底白块"则位极性反了 |
| 5 | 每 1875 字节一个墨块，共 8 个 | 数墨块 + 看排列方向 |
| 6 | 字节 0/50/150/300/1875/3750/7500/14999 处各一个 | 间距比例 = 字节↔像素换算 |
| 7 | 10x10 自校准点阵（3x3 点，间距 40x30） | 数到 100 个点、横 10 竖 10；点被拉成竖线=单元内行序错，横线=列序错 |
| 8 | 版本戳：全宽横条 + 23 格版本条 | 与 `check_build_stamp.py` 对照，确认烧的是哪一版 |

图案 2/3/5/6 **完全不依赖任何行列假设**，是判断"字节流如何映射到屏幕 2D 坐标"
的关键。图案 4 刻意用"白底 + 黑块"而不是"整屏全黑"—— 全黑在照片上无法与
"没点亮 / 没刷进去"区分开，带对照块才能一眼分开这两种情况。

诊断完成后请关掉该开关（`CONFIG_RLCD_SELFTEST`）。

> 离线校验映射公式不需要上板：
> ```powershell
> python tools/check_against_official.py   # 与官方 LUT 逐点比对（120000 像素）
> python tools/check_pixel_map.py          # 自身双射性（无重叠、无越界）
> python tools/sim_pipeline.py             # 行写入路径回归 + 整条管线出图
> ```
>
> `sim_pipeline.py` 里那条回归值得单独说：`bsp_display_write_luma_row()`
> 是唯一一处"手写位运算"的热路径，写错的现象只是**每隔一列或某几行像素
> 错位**，在纯色块上完全看不出来。它用 14940 个 (x, y, count, 图案) 组合
> 断言"单遍预取写入"与"逐像素写入"结果逐字节相同 —— 开发这一版时它确实
> 抓到过一个真实错误（见函数注释），所以**不要删掉它**。

> **⚠ 自检绝对不能写成 `for(;;)` 死循环（踩过的真坑）**
>
> 自检代码在 `ui_init()` **之前**。如果把它写成死循环，后面的 UI 代码就变成
> **不可达代码**，链接器（`-ffunction-sections` + `--gc-sections`）会把
> **整个 UI 和 LVGL 全部丢掉**：
>
> | | 镜像大小（量级） | 现象 |
> |---|---|---|
> | 正常 | **约 1.7 MiB** | 自检后进主界面 |
> | 自检写成死循环 | **约 0.3 MiB** | 永远只显示自检图案，界面永不出现 |
>
> 而**编译和烧录都不报任何错**，只看串口也正常——极难发现。
>
> 现在用 `CONFIG_RLCD_SELFTEST_ROUNDS` 控制跑几轮：
> `1` = 跑完就进主界面（正常使用）；调大 = 停在自检上反复拍照。
> 另有 `CONFIG_RLCD_SELFTEST_DWELL_SEC` 控制每张停留秒数（拍反光屏建议 ≥6 秒）。
>
> 回归检查方法：`ninja -C build` 后看 `build/esp32_rlcd_assistant.bin` 大小，
> **掉到 0.3MB 就是 UI 被优化掉了**。

### 7.8 开机自检动画

`main.c` 在 RTC 时间载入系统之后调用 `ui_start_boot_anim()`，时钟先跑一遍
约 **1.25 秒**的自检，再落到真实时间：

| 阶段 | 时长 | 画面 | 目的 |
|---|---|---|---|
| 全字段 | 0 ~ 0.26s | `88:88` | 四个数字位 + 冒号全点亮，确认都能出墨 |
| 滚动 | 0.26 ~ 1.25s | 四位数字滚动，每 150ms 从左到右锁定一位 | 确认每位数字都正常（老虎机效果） |
| 落位 | 1.25s | 真实时间 | 交还 1Hz 常规刷新 |

实现要点（`view_clock.c`）：

- 用 `lv_timer`（45ms，约 22fps）而不是 `lv_anim`：每帧要自己判断"哪位已锁定"，
  直接算比差值驱动直观；动画结束 `lv_timer_delete()` 掉，不留常驻开销。
- 动画期间 `view_clock_update()` **不覆盖**时钟文本（否则 1Hz 刷新会把动画帧冲掉），
  但仍持续记录真实时间，结束时用它落位。
- `88:88` 在 56px 字体下实宽 **175px**，从 x=10 起会压到 x=168 的天气图标，
  所以自检期间把右上角的天气图标/温度/电费临时隐藏（`boot_anim_show_extras()`），
  结束时恢复 —— 顺带也像"先测屏幕、再上数据"的开机流程。
- 必须**在 RTC 载入之后**启动：`ui_init()` 时系统时间还是 1970，动画会先落到 00:00。

预览：`python tools/preview_ui.py --boot` 会画出第一段（`docs/ui_preview_boot.png`）。

## 8. 按键交互| 按键 | 操作 | 功能 |
|---|---|---|
| KEY (GPIO18) | 单击 | **右栏 +1 天**（周条高亮右移，可一路翻到下周） |
| KEY | 双击 | **日程列表往下翻一页**（解决一天 5 门课显示不下） |
| KEY | 长按 | 刷新天气 + 强制全屏重绘（擦残影，两个低频动作合成一个） |
| BOOT (GPIO0) | 单击 | **右栏 -1 天**（周条高亮左移） |
| BOOT | 双击 | **日程列表往上翻一页** |
| BOOT | 长按 | **日历展开 / 收起**（展开成整月，再按回到周条 + 列表） |

> 12/24 小时制现在没有按键了（让位给日历展开），网页控制台也暂未提供该项；
> `app_config_t.time_24h` 目前只做持久化，不参与界面渲染。需要固定 12 小时制
> 请直接改 `app_state` 的默认值并重新编译。

> BOOT 键在**上电瞬间**按住会进入下载模式，这是芯片行为，运行期当普通按键用。

---

## 9. Windows 中文环境的编码约束（重要）

这套工具链在中文 Windows 上有**一处**必须遵守的约束，踩中后报错信息极具误导性，
所以单独说明。

### 9.1 `partitions.csv` 必须是纯 ASCII

**原生 ESP-IDF 对 `partitions.csv` 的读取本身是 UTF-8 安全的**，但历史教训值得保留：

本工程早期用 PlatformIO(pioarduino) 构建时，它的构建脚本按下面的方式读分区表：

```python
with open(csv_path) as fp:        # 没有指定 encoding
    for line in fp.readlines():
        ...
```

没有指定 `encoding` 时 Python 用系统默认编码 —— 中文 Windows 上是 **cp936/GBK**。
只要文件里有一个 UTF-8 中文字符（哪怕在 `#` 注释里），就会变成：

```
UnicodeDecodeError: 'gbk' codec can't decode byte 0x9a in position 50
```

而这个异常发生在链接之后的体积检查阶段，所以 **firmware.elf 已经链接成功**，
你看到的却是一个和分区表毫无关系的失败。

**结论仍保持**：`partitions.csv` 里的注释一律用英文。分区表的详细说明
放在本文件第 3 节和 CSV 的英文注释里。

### 9.2 哪些文件可以有中文

| 文件 | 中文 | 原因 |
|---|---|---|
| `partitions.csv` | ❌ **禁止** | 见 §9.1，规避任何工具链的编码假设 |
| `*.ps1`（PowerShell） | ⚠️ 可以，但**必须带 UTF-8 BOM** | Windows PowerShell 5.1 读无 BOM 的 `.ps1` 时按系统 ANSI 代码页解码，中文注释会让解析器报一堆莫名语法错误 |
| `sdkconfig.defaults` | ✅ 可以 | kconfgen 显式用 UTF-8 |
| `CMakeLists.txt` / `Kconfig*` | ✅ 可以 | CMake/kconfgen 显式用 UTF-8 |
| `.c` / `.h` 源码 | ✅ 可以 | GCC 按 UTF-8 处理（`-finput-charset` 默认即 UTF-8） |
| `.py` 工具脚本 | ✅ 可以 | 文件头有 `# -*- coding: utf-8 -*-` |

> **注意**：`.c` / `.h` 里的注释避免出现"星号紧跟斜杠"的写法（例如写
> `fonts/` 目录通配）。IDF 6.1 的 GCC 15 会按
> `-Werror=comment`（注释内出现注释起始符）直接报错。写通配时把斜杠和
> 星号分开描述即可。
> 如果你自己往 `.ps1` 里加中文注释，记得用「UTF-8 with BOM」保存。

### 9.3 终端显示中文乱码是正常现象

在 GBK 代码页的终端里 `Get-Content` 一个 UTF-8 源文件会显示成 `锛`、`鈥` 之类的乱码。
**这是控制台解码问题，文件本身是好的**。VS Code 编辑器里看得正常就说明没问题。
需要让终端也正常显示的话：

```powershell
chcp 65001
```

### 9.4 IDF 6.1 的严格编译（重要）

IDF 6.1 用 **GCC 15**，默认把"GCC 15 新增的警告"当**错误**处理。
本工程在迁移中因此暴露并修掉了一批**真实的隐患**：

| 位置 | 原问题 | 修法 |
|---|---|---|
| `scheduler.c` | `strncpy` 在源串过长时不写终止符 | 改用 `strlcpy`（语义就是"截断但一定终止"） |
| `net_services.c` | `snprintf` 从 `wifi_ssid[33]` 拷进 `wc.sta.ssid[32]` | 改用 `strlcpy` 表达"有意截断" |
| `weather_client.c` | URL 拼接的长度检查是运行期的，编译器看不到 | 提取 `WEATHER_URL_CAP` 常量 + 精度限定符 |
| `view_clock.c` | `char buf[16]` 装中文日期需 18 字节、`temp[16]` 装温度需 17 字节 | **放大缓冲区**（这是真 bug） |
| `view_*.c` | 故意截断的字符串缓存用 `snprintf("%s")` | 改用 `strlcpy` |
| `lv_conf.h` | 注释里出现 `fonts/*.c`，`/*` 被判为嵌套注释 | 改写措辞 |

> 遇到此类报错**不建议直接关掉警告**。IDF 6.1 提供了一个更精准的开关：
> `menuconfig → Compiler options → Disable new warnings introduced in GCC 15`
> （`CONFIG_COMPILER_DISABLE_GCC15_WARNINGS`）。但更推荐先判断是否为真问题——
> 本工程那 6 处里有 1 处是真实缓冲区偏小。

## 10. 预期日志

正常启动应该看到（节选）：

```
I (xxx) app: ==================================================
I (xxx) app:   ESP32-S3-RLCD-4.2 天气 / 时钟 / 日程助手
I (xxx) app:   FreeRTOS + LVGL v9.3  |  ...
I (xxx) app: ==================================================
I (xxx) state: 状态中枢就绪 (... 字节快照)
I (xxx) rlcd: RLCD 就绪: 400x300 (原生 300x400), 1 bpp, SPI 10 MHz, FB 15000 字节 @0x...
I (xxx) lvgl_port: LVGL 9.3.0 就绪: 400x300, 双缓冲, 绘制缓冲 117 KB ×2
I (xxx) lvgl_port: LVGL 渲染任务启动于核 1
I (xxx) ui: 界面已构建: 通知栏 244x24 @(8,8), 左上 244x76 @(8,36), 预留区 244x176 @(8,116), 右栏 132x284 @(260,8)
I (xxx) i2c: 扫描 I2C 总线 ...
I (xxx) i2c:   发现设备 0x51          <- PCF85063
I (xxx) i2c:   发现设备 0x70          <- SHTC3
I (xxx) pcf85063: Control_1=0x00 STOP=0 OS=0 → 时间可信
I (xxx) shtc3: ID=0x0807 (期望高字节 0x08)
I (xxx) battery: ADC 校准已启用 (曲线拟合)
I (xxx) wifiSta: 获得 IP: 192.168.1.100  RSSI=-58 dBm
I (xxx) net: SNTP 已同步，系统时间 = 17xxxxxxxx
I (xxx) sched: 写入 3 条演示日程
I (xxx) weather: 天气刷新完成，耗时 1234 ms
I (xxx) app: 初始化完成，进入运行状态 (空闲内存: 内部 ... B / PSRAM ... B)
```

---

## 11. 资源占用（release 构建实测）

| 项目 | 占用 | 上限 | 比例 |
|---|---|---|---|
| Flash (.text + .rodata) | 2.31 MB | 4 MB (app 分区) | **58%** |
| 内部 RAM (static + .bss) | 175.9 KB | 341.8 KB | 51% |
| 内部 RAM（运行时空闲） | — | ~70 KB 余量 | — |
| PSRAM | 绘制缓冲 2×240KB + 任务栈 61KB + **LVGL 对象** ≈ 600KB | 8 MB | ~7% |

> `esp32_rlcd_assistant.bin` = **0x250250 = 2,426,448 B**（含内置网页；加网页前 0x2418C0）。
>
> **LVGL 的对象堆已经从内部 RAM 挪到 PSRAM**（2026-10）：
> `lv_conf.h` 里把 `LV_USE_STDLIB_MALLOC` 从 `LV_STDLIB_CLIB` 改成 `LV_STDLIB_CUSTOM`，
> 实现放在 `components/lvgl/lv_mem_psram.c`（`heap_caps_malloc(..., MALLOC_CAP_SPIRAM)`，
> PSRAM 不足时回退内部 RAM）。
>
> 为什么必须编进 `liblvgl.a`：`lv_mem.c` 引用 `lv_malloc_core()`，如果实现放在
> 别的静态库（比如 bsp）里，而链接顺序是 `liblvgl.a` 在前，就会
> `undefined reference to lv_malloc_core` —— 踩过一次。

> 显示层重构（RGB565 + FULL）把绘制缓冲从 2×117KB 提到 2×**234KB**，
> 面板帧缓冲 15KB 仍留在内部 RAM（要被 DMA 直接读，不冒 PSRAM 的风险）。
> 多花的 234KB PSRAM 换到的是"与官方示例同一条渲染链路"，
> 以及不再需要 L8 这条小众路径 —— 这笔账很划算。
>
> 实测 `esp32_rlcd_assistant.bin` = **0x1AAF30 = 1,748,784 B**（重构前 0x1AA420）。
> 只要它**没有掉到 0.3MB 左右**，就说明 UI/LVGL 没被链接器丢掉（见 §7.7）。

`firmware.bin` 约 1.7 MB，`firmware.factory.bin`（含 bootloader + 分区表）约 1.8 MB。

### 11.1 初始化顺序的两条硬约束

这两处写反了都会在启动 1~2 秒内崩溃，而且报错信息完全不提"顺序"二字，
所以单独列出来：

| 约束 | 写反的现象 |
|---|---|
| **先 `net_wifi_start()`，再 `net_time_start()`** | `assert failed: tcpip_callback  tcpip.c:318 (Invalid mbox)`<br>崩溃任务是 lwIP 的 tcpip 线程。原因：SNTP 的 `esp_sntp_setoperatingmode()` 内部调用 `tcpip_callback()`，而 tcpip 线程要等第一个 netif 创建后才存在 |
| **先 `bsp_display_init()`，再 `bsp_lvgl_init()`** | LVGL 的 flush 回调会往面板帧缓冲写像素，帧缓冲未分配会直接空指针 |

`net_time_start()` 内部已经加了保护（tcpip 线程没起来就推迟到拿到 IP 时再启动），
所以即使顺序写反也不会崩，但仍建议按正确顺序调用。

---

## 12. 排障

| 现象 | 原因与处理 |
|---|---|
| 屏幕全白 / 全黑，无内容 | 检查 SPI 引脚是否与原厂一致；看日志里 `RLCD 就绪` 是否打印 |
| 画面有竖纹/横纹、文字被"涂抹" | 帧缓冲像素映射问题，见 §7.6、§7.7。先跑 `tools/check_against_official.py`（公式对不对），再开自检图案逐张比对 |
| 整屏反色（白底黑字变成黑底白字） | 位极性写反，见 §7.6.1。自检图案 4 应为**白底 + 中央黑方块** |
| 画面闪烁、文字像被"涂抹"/拖影，但版式位置正确 | 刷新率过低，见 §7.6.2。检查 `D8h` 是否为 `0x80`（若为 `0xA6` 只有 16Hz） |
| 文字边缘发糊、小字被"啃"出洞 | 有人又给文字加了抖动。中文小字必须用**硬阈值**，见 §7.2 |
| **文字成横条纹**（有的字清楚、有的花） | 字库的 `box_w` 不是 8 的倍数，或 `stride != 0`。跑 `python tools/check_font_decode.py --all` 确认，见 §7.3.0b |
| **个别字变成方框** | 该字不在字库里。现在收了 GB2312 一级字（3755 字，覆盖 99%+ 常用字），罕见字才会缺。跑 `python tools/check_font_coverage.py` 定位，或把该字补进 `tools/build_fonts.py` 的 `CJK_UI` 后重新生成，见 §7.3.1 |
| **时钟或温度数字变成方框** | 时钟字体做过瘦身（只含 `0123456789:°APM`）。若给时钟加了新字符，必须同步更新 `tools/build_fonts.py` 的 `CLOCK_CHARSET`，见 §7.3.2 |
| 改了驱动/映射，界面却"没变化" | 先确认烧的是哪一版：看串口 `BUILD STAMP`，或开自检图案 8（§7.7） |
| 自检图案全黑或全白、界面却正常 | 历史问题，已修：`bsp_display_clear()` 的填值曾与画点极性相反，只有自检走 `clear()` 所以只有它坏。见 §7.6.1 的历史说明 |
| `esp_lcd_panel_io.h: No such file or directory` | 组件缺依赖：`components/bsp/CMakeLists.txt` 的 `REQUIRES` 里必须有 `esp_lcd` |
| 编译时 ninja 报 `CreateProcess failed: The system cannot find the file specified` | 不是代码问题：`ccache` 不在 `PATH` 里。新开终端后先激活 IDF 环境（§4.1） |
| `Failed to resolve component 'json'` | IDF 6.1 移除了内置 cJSON。确认 `components/json/` 存在且其 CMakeLists 已注册（本工程已 vendor） |
| `include_directories command is not scriptable` | 组件 CMakeLists 里用了非脚本化命令，见 §3.3 |
| `-Werror=format-truncation` / `stringop-truncation` | GCC 15 新警告，多数是真实隐患，见 §9.4 |
| 启动后 1~2 秒崩溃，报 `Invalid mbox` | SNTP 早于 WiFi 初始化，见 §11.1 |
| 上电约 1.5 秒随机位置崩溃 | 历史问题：帧缓冲越界写内存。现已加硬边界保护，见 §7.6 |
| WiFi 连不上 | ESP32-S3 只支持 **2.4GHz**，不支持 5GHz |
| `HTTP_CLIENT: config should have either URL or host & path` | `esp_http_client_init()` 要求必须给出 URL。本工程每次请求才 `set_url()`，所以初始化时用了一个占位 URL（已修）。别把这个占位去掉 |
| `BT_BTM: BTM_BleWriteAdvData, Partial data write into ADV` | BLE 传统广播包上限 **31 字节**。设备名 + appearance 等字段超限会被截断。已把设备名缩到 20 字节内并去掉 appearance（已修） |
| `Could not open COMxx, the port is busy` | 串口被其它程序占用（IDE 的串口终端），先关掉再 `idf.py flash` |
| 自检图案一直循环、界面永不出现，且**镜像只有 0.3MB** | 自检被写成了 `for(;;)` 死循环，UI 被链接器当不可达代码丢掉。见 §7.7 |
| `Your environment is not configured to handle Unicode characters` | 中文 Windows 控制台代码页问题，**不影响构建**。可设 `$env:PYTHONUTF8='1'` |
| 构建报找不到 `idf.py` | 新开终端后需先执行激活脚本，见 §4.1 |

### 12.1 排查显示问题的推荐顺序

显示层的任何改动，**先跑离线检查再上板**——它们能覆盖绝大多数"画错但能跑"
的故障，比拍屏幕照片快得多：

```powershell
python tools/check_against_official.py   # ① 与官方 LUT 逐点比对 + 序列 + 极性
python tools/check_pixel_map.py          # ② 映射自身是否仍是双射
python tools/check_cell_bits.py          # ③ 位序/极性常量与实现是否自洽
python tools/sim_pipeline.py             # ④ 整条 pipeline 在电脑上复现
```

上板之后：

1. `idf.py menuconfig` → 开启**裸机自检图案**（§7.7），看图案 0/1/7 是否规整
2. 图案 2/3/5/6 **不依赖映射**，用它们判断"字节流 → 屏幕坐标"的真实关系
3. 用 `tools/sim_pipeline.py` 的输出与屏幕现象对比：
   - 一致 → 问题在映射/数据组织（回到 ①②③）
   - 不一致 → 问题在 SPI/硬件/上游渲染
4. 若整屏上下颠倒：menuconfig 里切换 `RLCD_PIXEL_MAP_ROW_INVERTED` /
   `ROW_NORMAL`（§7.6）
5. 若画面闪烁/拖影而版式正常：查 `D8h` 刷新率设置（§7.6.2），
   16Hz vs 25.5Hz 的差别看起来很像映射错误
6. 需要时开启 coredump 定位（`sdkconfig.defaults` 已启用 `CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH`）

## 13. 后续可扩展方向

工程已经为下面这些留好了接口：

- **语音助手**：ES8311 + ES7210 + 双麦已在硬件上，`board_cfg.txt` 的 I2S 引脚
  （mclk=16, bclk=9, ws=45, din=10, dout=8, pa=46）可直接复用
- **手机配网 / App**：`net_ble_start()` 目前只做广播，可以加 GATT 服务
- **日程录入**：`scheduler_upsert()` 已完整实现，缺的是交互入口
  （可用 BLE、串口命令或 SD 卡导入）
- **真灰阶**：ST7305 在 4bpp 模式下每半字节有 4 级灰阶（0x00/0x05/0x0A/0x0F），
  只需把 `bsp_display_write_luma_row()` 里的二值阈值换成 4 级量化
- **OTA**：已实现（OTA 写分区 + 启动健康标记 + 失败回滚，见 §17.5）
- **SD 卡**：已实现 FAT 挂载、ICS/一般文件上传下载删除、容量/文件列表 API、运行日志
  256KB×2 轮转和 OTA 暂存；设备端 ICS 展开仍可后续补充
- **MQTT / Home Assistant**：`app_state` 已是单一数据源，加一个上报任务即可

---

## 14. 参考

- [微雪 ESP32-S3-RLCD-4.2 文档](https://docs.waveshare.net/ESP32-S3-RLCD-4.2/)
- [微雪 ESP-IDF 示例说明](https://docs.waveshare.net/ESP32-S3-RLCD-4.2/ESP-IDF)
- [ST7305 数据手册](https://www.waveshare.net/w/upload/5/5d/ST_7305_V0_2.pdf)
- **微雪官方 Demo（本机，★ 本工程的对照基线）** ——
  `<ESP32-S3-RLCD-4.2-Demo>/02_ESP-IDF/09_LVGL_V9_Test/`。
  同一块面板上"确认能正常显示"的权威实现：
  `components/port_bsp/display_bsp.cpp` 给初始化序列与 `InitLandscapeLUT()`
  位序公式，`main/main.cpp` 给 flush 回调与极性判断，
  `components/app_bsp/lvgl_bsp.cpp` 给 RGB565 + FULL 的绘制配置。
  **本工程的显示层就是按它重构的**：24 条初始化命令逐条相等、
  120000 个像素的 (字节下标, 位掩码) 逐点相等、极性/刷屏时序相同，
  由 `tools/check_against_official.py` 机器核对，改驱动后请跑一次
- **微雪官方 Demo（LVGL v8，仅作参考）** —— `02_ESP-IDF/10_FactoryProgram/`。
  显示驱动内核与 09 一致，但 UI 侧是 LVGL v8 的 `lv_disp_drv_t` API，
  在 LVGL v9 下已删除，**不要照抄它的 LVGL 部分**
- [rtt-pkgs-st7305](https://github.com/Sunwancn/rtt-pkgs-st7305) ——
  RT-Thread 的 ST7305 驱动：把 `write_pix_raw()` 的位规则写成了显式代码。
  ⚠ 它配的是**列优先索引 + 位序镜像**，与官方逐像素等价但不是同一套写法，
  详见 §7.6 与 `tools/check_cell_bits.py`
- [ESPHome ST7305 RLCD](https://github.com/kylehase/ESPHome-ST7305-RLCD) ——
  多型号 ST7305 驱动，含 200x200 竖屏（4 列 x 2 行）的对照实现
- [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32) ——
  其 `main/boards/waveshare-s3-rlcd-4.2/` 是同一块板子的完整板级驱动
- [LVGL v9 文档](https://docs.lvgl.io/9.3/)
- [和风天气开发文档](https://dev.qweather.com/docs/api/)
- [和风天气身份认证](https://dev.qweather.com/docs/configuration/authentication/)
- [ESP-IDF 编程指南](https://docs.espressif.com/projects/esp-idf/zh_CN/v5.5/esp32s3/)

---

## 15. 工程约定

- 纯 C（IDF 6.1 的编译器默认 `-std=gnu23`），中文注释，文件头 `@file` / `@brief`
- 板级驱动（`components/bsp`）**不依赖任何业务逻辑**，只暴露 `bsp_*` 接口
- UI 组件**不直接读全局变量**，只通过 `app_state_snapshot()` 拿数据
- 所有跨任务共享数据必须走 `app_state`，不要在别处放全局可变状态
- 生成的代码（`icons.c`、`fonts/*.c`）不要手工编辑，改生成脚本
- **显示层以官方 `09_LVGL_V9_Test` 为唯一基线**：改 `bsp_display.c` /
  `bsp_lvgl.c` 的初始化序列、位序公式、极性、刷屏时序之后，
  **必须**跑 `python tools/check_against_official.py` 并保持全绿。
  不要引入"等价写法"—— 等价关系（下标转置 + 位序镜像）对人是不可读的，
  两份写法混在一起必然出错，见 §7.6
- **位极性只有一个方向**：位 1 = 白、位 0 = 黑。`bsp_display_clear()` 的填值
  必须与画点函数同源；历史上正是这两处相反，导致"自检全坏而界面正常"
  （见 §7.6.1 的历史说明）。新增任何直接改帧缓冲的代码，都要走
  `RLCD_FB_INK_BIT` / `RLCD_FB_PAPER_BIT`，不要写 0x00/0xFF 字面量

### 15.1 排查纪律（吃过亏，写下来）

1. **不要连着猜。** 同一个问题最多提一个假设、做一次验证；验证没证实就回去补
   证据（读 IDF 源码 / 抓真实响应 / 对比一份能工作的实现），不要接着换下一个
   猜想继续试。
   反面教材：天气 TLS 失败时我连着换了「分区表 / TLS 版本 / AES 小数据优化 /
   硬件 GCM」四个方向，每次都重建+烧录，一个都没中，还白白多烧了四轮。

2. **先找一份「已知能工作」的实现对照。** 本工程的和风对接有现成参照：
   `D:\Project\ClockAndWeatherMonitor\src\weather.cpp`（Arduino/PlatformIO 版，
   实测正常）。对照一眼能看出的差别，比自己推快得多。该实现已确认的事实：
   - API Host 就是 `https://n92k5qhnmh.re.qweatherapi.com`（带 scheme，与我们一致）
   - `/geo/v2/city/lookup`、`/weatheralert/v1/current/{lat}/{lon}` 均可用
   - **`/v7/warning/now` 对新账号返回 403**，所以预警必须走 `weatheralert/v1`
   - gzip 用 `tinfl_decompress_mem_to_mem(..., flags=0)` 解，与我们一致
   - 它用 `client.setInsecure()` 跳过证书校验。**注意**：后来实测证明
     "跳过证书校验"**并不能**解决我们的握手失败（见 §15.2），
     因为它跑在 IDF 5.x 上，本来就碰不到 6.1 的那个问题 ——
     不要把"参考实现这么做"当成"这么做就能修好"。

3. **报错先查字面含义，别按直觉归类。** 例：`mbedtls_ssl_handshake returned -0x008D`
   看起来像"证书错误"，但在 `mbedtls/library/ssl_tls.c` 里 `-0x8D` 被映射成
   **`MBEDTLS_ERR_SSL_INVALID_MAC`**（AEAD 认证失败），返回点是
   `port/aes/esp_aes_gcm.c:749`（GCM tag 不匹配）。
   读那几行源码花五分钟，胜过四次烧录。

4. **分区表只追加，绝不动已有分区。** 挪动 `otadata`/`phy_init`/`coredump`
   会牵连按分区表查表的东西（PHY 校准、安全存储等），排查成本极高。
   课表最早追加了独立的 `sched` 分区；后来扩到 2MB 时只把从未使用的 `storage`
   偏移改成 `sched2`，旧 `sched` 原地保留做一次性数据迁移（见 `partitions.csv`）。

5. **改配置要改 `sdkconfig`，不是 `net_config.h` 的 `#else` 分支。**
   `net_config.h` 里长这样：
   ```c
   #ifdef CONFIG_APP_QWEATHER_LOCATION
   #define APP_QWEATHER_LOC_DEFAULT    CONFIG_APP_QWEATHER_LOCATION   // ← 正常构建走这支
   #else
   #define APP_QWEATHER_LOC_DEFAULT    "101280703"                    // ← 只是兜底，不生效
   #endif
   ```
   因为 `CONFIG_*` 在 `sdkconfig` 里有定义，条件编译永远走上面那支，
   **改下面的兜底值不生效**。改配置用 `menuconfig`，或直接改 `sdkconfig`。
   （真实踩过：改了 `net_config.h` 的兜底值，构建后行为完全没变。）

### 15.1.1 天气"永远停在等待天气数据"的两个静默失败点（已修复）

状态栏停在 `等待天气数据`（而不是 `天气同步失败`）说明**一次请求都没发出去**——
因为只要发过，失败就会写进 `weather.last_error`。代码里原本有两处会安静地什么都不做：

1. **`net_task` 的联网/校时门限**
   ```c
   if (net_is_connected() && net_time_seconds_since_sync() >= 0) { 拉天气 }
   ```
   `net_time_seconds_since_sync()` 在 **SNTP 成功同步过之前**恒为 -1。而 RTC
   （PCF85063，带电池）在开机时就已经把时间带起来了，屏幕上的时钟/日期完全正常，
   于是出现"时间对、网络通、天气就是不动"，日志里还只有一句"网络不可用"。
   NTP（UDP/123）被路由器或运营商挡掉时必然踩中。
   现在改为按**系统时间本身**判断（`app_time_is_sane()`：晚于 2023-11-14 即可），
   TLS 证书校验只要求时间大致正确，根本不需要 SNTP。

2. **`weather_client_refresh()` 的早退**
   ```c
   if (!s_configured || s_client == NULL) return WEATHER_ERR_NO_CONFIG;  // 不动 app_state
   ```
   HTTP 客户端创建失败（内部 RAM 不够时会发生）会让每一轮刷新都从这里静默返回。
   现在会打 `ESP_LOGE` 并 `app_state_weather_fail()`，界面显示"天气同步失败"。

顺带加了两条排查信息：

- 每轮请求前打印 `内存：内部空闲 … B / 最大块 … B / PSRAM 空闲 … B`
  （对照 §15.2 的 `alloc(4770) failed`，一眼能看出是不是内存问题）；
- 失败后 **2 分钟**重试，而不是干等一个完整周期（默认 30 分钟）；
  网络/时间没就绪时每 10 秒打一行说明，不再沉默。

另：MQTT 电费客户端已改为 `heap_caps_calloc(..., MALLOC_CAP_SPIRAM)`——
它的 2KB 接收缓冲常驻内部 RAM，正好是从 TLS 手里抢走的那部分。

### 15.1.2 `ESP_ERR_HTTP_FETCH_HEADER`：keep-alive 复用了一条死连接（2026-10 修复）

现象（串口）：

```
W weather: 请求失败 https://<host>/geo/v2/city/lookup?location=101280703&lang=zh: ESP_ERR_HTTP_FETCH_HEADER
W weather:   （TLS 握手失败；失败码见上一条 esp-tls-mbedtls 日志）   ← 这句是误导
```

URL 完全正确说明 Host/Key/位置都没问题，**不是配置错误**。

`ESP_ERR_HTTP_FETCH_HEADER` 是"读响应头失败"，和 TLS 握手是两回事
（原来那句提示对所有失败都打，已改成按错误码说话）。

根因有两个，凑在一起就是"一失败就再也连不上"：

1. **`CONFIG_APP_HTTP_KEEPALIVE=y`**（当时 Kconfig 的默认值就是 y）。
   keep-alive 会让一轮刷新里的 4 个请求复用同一条 TLS 连接；空闲 30 分钟后再
   发请求时对端早关了，写进去的请求读不到响应头 → `ESP_ERR_HTTP_FETCH_HEADER`。
   **默认值已改为 n**，help 里也写清了这个坑。
2. **IDF 在 FETCH_HEADER 分支不关连接**。`esp_http_client_perform()` 里只有
   `errno == ENOTCONN`（收到 FIN）才会 `esp_http_client_close()`，其它读失败
   都直接 return —— 于是这条坏连接被下一次请求继续复用，每次都报同样的错。

修法（两处都必要）：

```c
/* weather_client.c：失败后强制关连接，坏连接不许留到下一轮 */
if (err != ESP_OK) {
    ESP_LOGW(TAG, "请求失败 %s: %s（%s）", url, esp_err_to_name(err), http_err_text(err));
    esp_http_client_close(s_client);
    ...
}
```

```ini
# sdkconfig：回到文档默认，每次请求用新连接
# CONFIG_APP_HTTP_KEEPALIVE is not set
```

代价是一轮刷新要做 4 次 TLS 握手（内存够，§15.1.1 已经把内部 RAM 从 11KB 提到 ~70KB），
换来的是"任何一次失败都不会把连接状态弄脏"。

顺带：`http_err_text()` 现在把 `ESP_ERR_HTTP_CONNECT / FETCH_HEADER /
CONNECTION_CLOSED / WRITE_DATA / MAX_REDIRECT` 分别翻成中文，
不再一律打"TLS 握手失败"。

#### 还有第二层：`esp_http_client` 的状态机残留（决定性证据是 **13 ms**）

关掉 keep-alive 之后仍然失败的日志长这样：

```
I (156520) weather: 天气配置已生效: host=... key_set=1
I (156520) weather: 内存：内部空闲 46927 B / 最大块 31732 B / PSRAM 空闲 7805816 B
W (156533) weather: 请求失败 .../geo/v2/city/lookup?...: ESP_ERR_HTTP_FETCH_HEADER
W (156552) weather: 天气刷新失败 rc=-3，耗时 32 ms
```

**13 毫秒**是关键：到公网服务器走一次 TCP + TLS 握手不可能这么快，
说明 `esp_http_client_perform()` 根本没去 connect —— `client->state` 还停在
上一轮失败的 `HTTP_STATE_REQ_COMPLETE_DATA`，状态机直接从"读响应头"那一步开始，
立刻失败，然后把这个坏状态继续传给下一轮。

IDF 在 FETCH_HEADER 分支既不重置 state 也不关连接（见上面的源码），
所以只调 `esp_http_client_close()` 并不够。最终修法是**每轮刷新重建客户端**：

```c
weather_apply_pending();
weather_client_reopen();      /* cleanup + init，永远从 INIT 状态开始 */
```

代价是每轮多几 KB 的分配（30 分钟一次），换来的是"任何一轮失败都不会污染下一轮"。

另外把连续失败的间隔改成 **15 秒 × 3 次**，之后才退到 2 分钟 ——
传输层偶发失败重连一次通常就好了，没必要让用户干等。

### 15.2 天气 HTTPS 全站崩溃的根因（已修复）

**结论先行：不是证书、不是和风、不是 JWT、不是 TLS 版本、不是 AES 硬件加速 ——
是内部 RAM 耗尽，mbedTLS 申请不到 TLS 缓冲。**

修复只有一行：

```ini
CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y     # 让 mbedTLS 从 PSRAM 分配
```

#### 真实报错长什么样

```
W weather: 堆: 内部空闲 19343 B / 最小 3428 B，PSRAM 空闲 7895684 B，最大可分配块 14324 B
E Dynamic Impl: alloc(4770 bytes) failed
E esp-tls-mbedtls: mbedtls_ssl_handshake returned -0x008D
```

关键在**第一行和第二行**：内部堆只剩 19KB（历史最低 3.4KB），而 PSRAM 有 7.9MB
完全闲置。`alloc(4770) failed` 才是真错，`-0x008D` 只是**次生错误**。

#### 为什么这个 bug 骗了所有人（含我自己）

`-0x8D = -141`，在 `mbedtls/library/ssl_tls.c` 的错误映射表里是

```c
{ PSA_ERROR_INVALID_SIGNATURE, MBEDTLS_ERR_SSL_INVALID_MAC },
```

查表查到的是 **`MBEDTLS_ERR_SSL_INVALID_MAC`（AEAD 认证失败）**，于是很自然地
沿着"密码学/证书"方向查下去 —— 而实际上这个映射只是**错误码在压力下的巧合**：
内存分配失败后 mbedTLS 内部状态错乱，最终以这个码浮出水面。

**教训：`ssl_tls.c` 的映射表只能说明错误码"叫什么"，不能证明"为什么"。
必须往上看第一条 E 级日志** —— `Dynamic Impl: alloc(...) failed` 从始至终都在
日志里，只是被后面那条更"像回事"的 TLS 错误盖住了。

#### 为什么是"所有站点"都失败

内存不足与对端无关，所以百度、GitHub、和风**全部**失败，而且每站只花约 90ms
（连缓冲区都申请不到，根本进不了握手）。这一点本该更早提示我"不是对端问题"。

#### 正确的一次性判定方法

跨站点对照 + **打印堆**（`heap_caps_get_free_size` / `get_largest_free_block`）。
两者一起看，一眼就能区分"对端/证书问题"和"本地内存问题"。诊断代码见
`weather_client.c` 的 `tls_probe_run()`（由 `CONFIG_APP_TLS_PROBE` 控制，
平时关闭）。

#### 连带发现：IDF 自带证书包缺 `ISRG Root YR`

内存修好后，GitHub 立刻 200，而和风仍然失败（`ESP_ERR_NOT_SUPPORTED`）——
这一层才是真正的证书问题：ESP-IDF 6.1 的 `cacrt_all.pem`（145 张根）**不含**
Let's Encrypt 新的 `ISRG Root YR`，而和风 2026 年已切到那条链。
用 `tools/fetch_qweather_ca.py` 生成的内嵌 CA（`qweather_ca.h`）即可解决，
`CONFIG_APP_WEATHER_VERIFY_CERT=y` 保持**完整证书校验**（不是 insecure）。

#### 这次排查的时间都花在哪了（反面教材）

| 试过的方向 | 结果 |
|---|---|
| 改分区表（扩 NVS、挪 otadata/phy_init/coredump） | ❌ 无关，还引入风险 |
| 钉 TLS 1.2 | ❌ 无关 |
| 关 `MBEDTLS_AES_HW_SMALL_DATA_LEN_OPTIM` | ❌ 无关 |
| 关 `MBEDTLS_HARDWARE_AES`（纯软件 AES） | ❌ 无关 |
| 关 keep_alive | ❌ 无关（且那一轮配置本身有 setup 错误，结论不可用）|
| 跳过证书校验（setInsecure） | ❌ 无关，白降安全性 |
| 加内嵌 CA | ✅ **有用**（解决第二层：缺 ISRG Root YR）|
| `MBEDTLS_EXTERNAL_MEM_ALLOC=y` | ✅ **真修复**（解决第一层：内存不足）|

后两个才是有效改动。前面的方向之所以全是错的，就是因为**没先看第一条
E 级日志、没先量内存**。

---

## 16. 电费提醒（MQTT 定时报告 + 主动查询）

### 16.1 数据链路与查询状态机

日期行右侧显示 `剩余XX.XX度`；低余额或异常时整块反色。设备同时兼容两种数据源，
均读取 `rooms[0]` 的 `name / balance / usage / status`：

| 通道 | 默认主题 | 用途 |
|---|---|---|
| 定时报告 | `electricity/reminder` | 接收 `electricity_report` 和 `lowBalanceAlerts` |
| 查询指令 | `electricity/reminder/command` | 以 QoS 1 发布 `{"cmd":"query","requestId":"..."}` |
| 查询响应 | `electricity/reminder/response` | 接收 `electricity_response` 的成功或失败结果 |

主动查询在连接成功并**先完成响应主题订阅**后发起，默认每 5 分钟一次，周期可在
网页或上位机改成 1~1440 分钟。设备用 `requestId` 关联并去重；10 秒无响应时用
**相同 requestId 和完整 payload** 重试，最多 2 次。失败响应使用 `error.code`
记录原因，`busy / invalid_command / missing_account / query_failed / room_not_found`
不会覆盖最后有效余额。查询当前不指定 `roomVerify`，即查询全部绑定房间并取第一间。

### 16.2 配置与告警

Broker、用户名密码和三个主题均可通过 `GET/POST /api/config` 或上位机配置；
新增 JSON 字段为 `command_topic`、`response_topic`、`query_interval_min`。
旧 NVS 配置升级时自动补默认主题与 5 分钟周期。编译期旧选项仍有：
`APP_ELEC_MQTT_HOST / PORT / TOPIC / USER / PASSWORD / LOW_KWH`。

`normal` 为正常；`warning / overdue / abnormal` 均按异常显示，旧报告的
`lowBalanceAlerts` 非空也会触发反色。`APP_ELEC_LOW_KWH` 是可选本地阈值，默认 0 关闭。

### 16.3 MQTT 客户端与排障

`components/app_core/mqtt_client.c` 支持多主题 QoS 1 订阅、QoS 1 发布及异步
PUBACK，收发单包上限 8KB，接收缓冲驻留 PSRAM。它不依赖 esp-mqtt，仍保持离线可构建。
90 秒收不到任何包（含 PINGRESP）会主动重连，连接失败按 5 → 10 → 20 → 30 秒退避。

串口或网页日志搜索 `elec`：`已发布电费查询` 表示指令已发出；`查询电费` 表示收到
有效响应；`响应超时`、`busy` 或其它 `error.code` 表示本轮失败并保留旧数据。

### 16.5 预览

```powershell
python tools/preview_ui.py                      # 正常态（docs/ui_preview.png）
python tools/preview_ui.py --elec-low           # 余额不足态（docs/ui_preview_elec.png）
```

真机字体是 1bpp 点阵、预览用的是矢量字体近似，但坐标全部来自 `ui_theme.h`
的 `CLOCK_ELEC_*`，改几何时两边一起改；改文案后跑 `python tools/check_layout.py`。

---

## 17. 内置网页（OTA / 日程 / 日志 / 状态）

设备自己跑一个 HTTP 服务器，浏览器打开 `http://<设备IP>/` 就是控制台。
页面是**左右两栏**：左栏看状态、改地址；右栏（从「运行日志」开始）看日志、
传日程、升固件。窄屏（手机竖屏，<960px）自动退回单栏。

![网页控制台](docs/web_preview.png)

![网页控制台 · 任务管理器（CPU 页）](docs/web_tm_cpu.png)

IP 在串口里能看到：

```
I (2xxx) web: 内置网页已启动: http://192.168.3.19/ （页面 <N> 字节 gzip，<URI 数量> 个 URI）
```

| 页面区块 | 接口 | 说明 |
|---|---|---|
| 顶部大时钟 | `GET /api/state` | 每秒刷新：时间、日期、星期、运行时长 |
| 状态卡片 | 同上 | Wi-Fi（IP/RSSI/校时）、电量、室内温湿度、天气、电费、日程计数 |
| 任务管理器 | 同上（`tm` + `pwr` 字段） | **二级菜单切换三页**（见 §17.0.4）：<br>**CPU**：核 0 / 核 1 / 总体 三块独立曲线，每块带 CPU% 与 **当前主频**，再加按任务的 CPU 与栈使用率<br>**内存**：内部 RAM 空闲·最低·最大块、PSRAM、栈使用率表<br>**功耗**：六项估算电流 + 80/240 MHz 档位占比 + "还能省多少" |
| 服务连通性 | 同上（`svc` 字段） | 天气 API / MQTT / NTP：通没通、多少毫秒、失败原因、上次成功多久以前 |
| 管理登录 | 顶部「管理令牌」 | 配置/OTA/日程写/排障接口需要 `Authorization: Bearer <token>`；令牌存 sessionStorage |
| 服务地址 | `GET/POST /api/config`（需令牌） | 天气 Host/位置、MQTT Host/端口/主题、NTP 三台服务器；GET 只回 `key_set` / `pass_set`，不回秘密 |
| 本机额度查询 | `GET/POST /api/quota`、`POST /api/quota/refresh`（需令牌） | 下发 HTTPS 接口、密钥和周期（1~1440 分钟），立即查询；密钥存 `/sdcard/secure/provider.json`，只回 `key_set` |
| 运行日志 | `GET /api/logs?tail=16384`（需令牌） | `esp_log` 的旁路（`log_capture.c`），最近 16KB |
| 日程上传 | `POST /api/sched`（需令牌） | `{"mode":"replace","items":[…]}`（mode 也可用 `append`）；replace 先整体校验、一次 persist，失败保留旧日程 |
| 日程导出 | `GET /api/sched?all=1`（需令牌） | 导出成 JSON 文件，改完再传回去 |
| ICS 原文件 | `GET/POST /api/calendar/ics`（需令牌） | 保存/下载 `/sdcard/calendar/calendar.ics`，不自动修改当前日程 |
| **ICS 导入日程** | `POST /api/calendar/ics/import?days=N`（需令牌 + Origin 检查） | 设备端解析 + 展开 RRULE 子集，**覆盖**全部日程；默认窗口 90 天（夹取 7~180）、最多 200 条；覆盖前备份到 `/sdcard/data/schedule_backup.json`，失败保留旧日程 |
| SD 卡状态 | `GET /api/sd`（需令牌） | 挂载状态、总/已用/剩余容量、`/sdcard/data` 文件列表（最多 64 个，超出 `truncated=true`）、SD 日志大小；未挂载时返回 200 + `mounted=false` |
| SD 卡文件 | `GET/POST /api/file?name=...`（需令牌） | 保存/下载 `/sdcard/data/` 下的文件，文件名只允许安全 ASCII 字符 |
| 删除 SD 文件 | `DELETE /api/file?name=...`（需令牌 + Origin 检查） | 删除 `/sdcard/data/<name>`；不存在 404、名字非法 400、未挂载 503 |
| SD 运行日志 | `GET /api/sd/log?tail=N`（需令牌） | `/sdcard/log/app.log` 尾部 N 字节（512~16384，默认 4096），`text/plain` |
| 上位机状态 | UDP `5005` / BLE GATT（HMAC） | 增量推送电脑资源、模型额度和 AI 状态，详见 `docs/host_interface.md`；HTTP `POST /api/host/status` 为旧版过渡接口 |
| 固件升级 | `POST /api/ota`（需令牌） | 请求体就是 `build/esp32_rlcd_assistant.bin`；有 SD 时先暂存 `/sdcard/ota/firmware.bin`，成功后删除该文件 |

### 17.0 服务连通性是怎么来的

每个外部依赖在**每次尝试后**都往 `app_state` 里写一条 `app_svc_t`
（`attempted / ok / latency_ms / code / reason / at`）：

| 服务 | 写入点 | 延迟的含义 |
|---|---|---|
| 天气 API | `weather_client_refresh()` | 本轮三个 HTTPS 请求的总耗时（含 TLS 握手） |
| MQTT | `elec_task()` 的 `mqtt_client_connect()` | DNS + TCP + CONNACK + SUBACK |
| NTP | `net_services.c` 的 `sntp_sync_cb()` | 从发起校时到拿到时间（含重传，不是纯 RTT） |

失败原因都是**给人看的中文**，例如 `TLS 握手失败（多为内部 RAM 不足）`、
`连接超时（端口不通或被挡）`、`已发起校时，等待服务器响应`。

### 17.0.1 运行期改地址

`POST /api/config` 只覆盖请求里出现的字段，然后：

```
net_config_save()            → 写入 NVS（下次开机继续用）
weather_client_apply_config()→ 更新 Host/Key/位置，清掉经纬度缓存
electricity_reconfigure()    → 电费任务断开重连（1~2 秒内生效）
net_time_set_servers()       → 改 SNTP 服务器并立即重新校时
ui_request_weather_refresh() → 马上拉一次天气（弱符号调用）
```

**保存后立即返回**：`POST /api/config` 只做 NVS 写入 + 读回校验 + 登记新配置，
不再在 httpd 任务里等三个服务重连（旧实现最多阻塞 20 秒，期间整个网页服务都卡住）。
重连在后台进行，结论直接看页面的「服务连通性」卡片（`/api/state` 的 `svc` 字段）。
响应里保留 `saved.match` 和 `key_set` / `pass_set`，用于确认秘密是否已保存：

```json
{"ok":true, "applied":true,
 "saved":{"match":true,"weather_host":"…","key_set":true,
          "mqtt_host":"…","mqtt_port":12065,"pass_set":false,"ntp1":"…"}}
```

`net_task` 不再缓存启动时的 `weather_interval_min`：它每个循环用
`net_config_snapshot()` 读当前值，网页改周期后最迟 5 秒内按新周期重新判定，
不需要重启任务或设备。失败重试中的短间隔不会被用户的正常周期覆盖。

### 17.0.2 "改了配置不生效"的两个根因（2026-10 修复）

用户反馈：把和风 API Key 剪掉再粘回去、保存，读配置也正常，但天气还是连不上。
查出两个独立的问题，**第二个是共性问题**：

1. **`net_task` 的定时刷新其实只跑过一次。** 上一版把 `need_fetch` 置 false 之后
   再也没置回 true，于是：
   - 每 30 分钟的定时刷新只在开机时执行了一次；
   - 失败后的 `WEATHER_RETRY_MS`（2 分钟）重试也从来没触发过。

   结果是"保存 → 试一次 → 失败 → 一整天都是红的"，看起来像配置没生效。
   现在改成：`since_try_ms >= wait_ms` 就把 `need_fetch` 重新置 true。

2. **配置的应用依赖"下一次请求"，而那个请求不一定会来。** 天气配置是懒应用的
   （`weather_apply_pending()` 在 `refresh()` 开头执行，这样才不会和正在进行的
   HTTPS 请求抢同一个 `esp_http_client` 句柄）。一旦触发条件不满足
   （网络未就绪、时间无效、手动标志被吃掉），新配置就永远不生效。
   现在：网络未就绪时手动刷新标志会**重新排队**而不是被丢掉；
   并且保存后主动触发一次刷新 + 等待结果。

3. **`weather_apply_pending()` 放在了早退检查之后。** 这是最后一个、也最隐蔽的一个：
   ```c
   if (s_cfg.qweather_key[0] == '\0') { return WEATHER_ERR_NO_CONFIG; }  // 读的是旧配置
   ...
   weather_apply_pending();      // 新配置在这里才应用 —— 永远走不到
   ```
   只要 `s_cfg` 里的 Key 曾经是空串（比如某次剪切后先保存了一下），之后**无论怎么
   改配置都不会生效**，因为每轮刷新都在前面直接返回了，只有重启才能恢复。
   现在把 `weather_apply_pending()` 移到函数第一行，早退检查看到的永远是最新配置。

顺带修了 MQTT 的退避睡眠：失败后退避最长 30 秒，原来是 `vTaskDelay` 一觉睡到底，
网页点保存要等它睡醒才重连（重连测试直接超时）。现在切成 500ms 一片，
每片检查一次 `s_reconfig_req`。

### 17.0.3 保存后怎么确认"文本真的存对了"

`POST /api/config` 的响应里有一段 `saved`，是**从 NVS 重新读回来**的值（不是请求里的）。
秘密字段只回布尔状态，不回原文：

```json
"saved": {"match": true,
          "weather_host": "…re.qweatherapi.com",
          "key_set": true,
          "weather_loc": "…",
          "mqtt_host": "…", "mqtt_port": 12065,
          "pass_set": false,
          "ntp1": "ntp.aliyun.com"}
```

页面显示成：`设备读回：<host>  Key=已设置  MQTT密码=空`。
服务端在发布内存配置前会做 `memcmp` 读回校验；不一致时返回 500，旧配置保持生效，
并打一条 `ESP_LOGE`（不输出秘密内容）。

另外天气失败原因现在会带 HTTP 状态码，因为"401"和"超时"是两种完全不同的下一步：

| 页面显示 | 含义 |
|---|---|
| `HTTP 401（Key 无效、无权限或额度用尽）` | 存进去的 Key 不被接受 |
| `HTTP 404（Host 或接口路径不对）` | Host 填错了 |
| `HTTP 429（调用超量（免费额度））` | 请求太频繁 |
| `HTTP 请求失败（超时/非 200/DNS）` | 没拿到状态码：DNS/TCP/TLS 层就失败了 |

**不需要重启**。配置结构体 `app_config_t` 只允许在**末尾追加**字段——
NVS 里存的是整个结构体的 blob，`net_config_load()` 允许"旧 blob 比新结构体短"，
缺的尾巴用默认值补，所以老设备升级不会读出乱码。

### 17.0.4 任务管理器（CPU / 内存 / 省电 三页签）

左栏「任务管理器」模仿 Windows 任务管理器：上方三个页签切换，1 秒刷新，
每个页签底部都有一条 **60 点（60 秒）的迷你曲线**（内联 SVG，不依赖 canvas）。

| 页签 | 内容 | 数据来源 |
|---|---|---|
| **CPU** | 核 0 / 核 1 / 合计占用、当前主频、CPU 曲线、按任务的 CPU% 与栈使用条 | `tm.cores` / `pwr.mhz` / `tm.tasks`（`uxTaskGetSystemState` 相邻两帧增量） |
| **内存** | 内部 RAM 空闲/历史最低/最大连续块、PSRAM 空闲、内部 RAM 曲线、每个任务的栈使用率 | `tm.mem` + `TaskStatus_t.usStackHighWaterMark`（**单位是字节**，IDF 与 vanilla 不同） |
| **省电** | 正常/省电状态、手动开启/关闭/切换、Wi-Fi 与秒显策略 | `pwr.save_mode` 与手动控制 |

> CPU 页底部还有两个 **频率实验按钮**（`GET /api/pmtest?ms=10000&core=1&busy=0|1`）：
> 一个是"占用核 1 十秒"（满载），一个是"只持锁十秒"（不干活）。
> 当前策略始终固定 240 MHz；这两个按钮只用于观察任务负载，不再切换频率
> 下观察 `CPU_FREQ_MAX` 锁把主频拉回 240。实测数据见 `docs/power_plan.md`。

采样由 **sensors 任务的 1 Hz 心跳**驱动（`power_model_tick()`，不再单独建
`esp_timer`），不是"网页来了才采"——否则关掉页面就没有历史曲线了。
曲线是环形缓冲，最多 60 点。采样与网页读取共用一把互斥锁并返回结构体副本，
避免多任务同时读写 `s_rep` 造成字段撕裂。

> **关于"每核主频"**：ESP32-S3 的两个核**共享同一个 CPU 时钟**，没有独立分频，
> 所以核 0 / 核 1 显示的主频必然相同。页面显示的是**最近 1 秒的时间加权平均**
> （`pwr.mhz_cur`，由 `esp_pm` 的模式时间做两帧差分算出来）；瞬时值不能用 ——
> 任何任务被唤醒的瞬间，中断都会先把频率拉回最高档，读到的一直是 240。

> 栈使用率要"申请量"才能算，而 FreeRTOS 只给 `usStackHighWaterMark`（剩余量）。
> 所以任务创建时调一次 `power_model_note_stack(name, bytes)` 登记；
> IDF 自带的任务（`esp_timer` / `tcpip` / `wifi` / `httpd` / `lvgl` …）
> 在 `main.c` 和 `web_server.c` 里按 Kconfig / 已知常量补登记。

省电页只提供手动模式切换：默认正常性能，开启后 Wi-Fi 按需唤醒并关闭秒显示。
CPU 始终固定 240 MHz，不根据 USB 插拔自动切换，也不再展示功耗或续航估算。

需要的构建开关（已加进 `sdkconfig.defaults`）：

```ini
CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=y
CONFIG_FREERTOS_RUN_TIME_STATS_USING_ESP_TIMER=y
```

没有它 `ulRunTimeCounter` 恒为 0，CPU 那一项会一直显示空载。
`/api/state` 里的 `pwr` 对象同时给出 `cpu_pct / mhz / flush_s / flush_pct /
ble_sleep / pm / save`，便于对照分析。

卡片底部还有一行 **「CPU 占用：<任务名> x.x% · …」**（`pwr.tasks`，降序前 8 名，
已剔除 `IDLE*`）：它是拿同一份 `uxTaskGetSystemState()` 的任务计数器做**相邻两帧
的增量**，按名字匹配算出来的。想知道"CPU 到底花在哪"就看这一行 —— 典型分布是
`lvgl`（每秒一次整屏渲染）> `wifi` / `btController`（射频协议栈）> `net_ops` /
`sensors`（都是 1 Hz 轮询）。

### 17.1 实现要点

- **页面内嵌**：`web/index.html` → `tools/build_web.py` → gzip → `components/app_core/web_assets.c`
  （`const uint8_t web_index_gz[]`）。改页面后必须重新跑一次生成脚本：

  ```powershell
  python tools/build_web.py      # 打印源文件/gzip 后大小与压缩率
  ```

  不挂 SPIFFS 的理由：页面太小，为它初始化文件系统不值得；而且内嵌后
  "页面版本 = 固件版本"，不会出现页面调用了固件里不存在的接口。

- **日志旁路**：`log_capture.c` 用 `esp_log_set_vprintf()` 接管输出，
  先抄一份进 PSRAM 环形缓冲，再调原来的输出函数——串口行为完全不变。
  钩子里只用 `portMUX` 自旋锁 + `vsnprintf`，因为 **驱动层可能在中断里打日志**。
  写完环形缓冲后再调用 `sd_log_feed()`：它只做一次非阻塞的 StreamBuffer 入队，
  中断上下文/暂停期间直接返回，不 malloc、不碰 Flash。

- **OTA 是原始二进制 POST**（不是 multipart）：有 SD 卡时先流式写入
  `/sdcard/ota/firmware.bin`，再分块读回并调用 `esp_ota_write`；无卡时直接边收边写。
  镜像写进备用分区，`esp_ota_end()` 校验通过后 `esp_ota_set_boot_partition()`
  再重启；**上传中断不会切换启动分区**，仍从旧固件启动。
  SD 暂存是尽力而为的：读 body 前先探测（失败自动改直写）、先写 `.tmp` 校验后
  rename、rename 失败可从 `.tmp` 回读继续、失败后补齐目录并恢复日志、
  `?keep=1` 可保留暂存文件（默认成功后删除）。细节见 §2「OTA 与 SD」。
  期间 `sd_log_pause()` / `sd_log_resume()` 保证运行日志不会和 OTA 抢卡。

- **cJSON 的分配在 PSRAM**（2026-11，修 D1/D2）：`app_json_mem_init()` 在 `app_main`
  最早期（`log_capture_start()` 之前、任何 cJSON 使用之前）用 `cJSON_InitHooks()`
  把 cJSON 的 malloc/free 指向 PSRAM（失败回退内部 RAM）。194 条日程约 1500 个
  节点、约 100KB，以前全在内部 RAM：`POST /api/sched` 解析或
  `GET /api/sched?all=1` 导出时会把内部堆吃光，Wi-Fi 的 ppTask 随后分配失败并
  `ESP_ERROR_CHECK` abort。JSON 语义/接口不变，`cJSON_Print*` 的输出与
  `cJSON_Delete` 都走同一组 hook（`cJSON_free()` 也是）。

- **`ui_schedule_changed()` 用弱符号**：`app_core` 不能反向依赖 `ui`
  （会成环），所以 web_server 里声明成 `__attribute__((weak))` 再判空调用；
  `ui` 组件链接进来时它的强定义自动覆盖。

### 17.2 资源占用

> 具体字节数会随编译器和功能变化，**以 `idf.py build` 输出为准**，这里只给量级。

| 项目 | 量级 |
|---|---|
| 应用镜像 | 约 2.5 MiB（启用 BLE GATT；见构建输出的 `binary size`） |
| app 分区剩余 | 约 39%（每个 ota slot 4 MiB） |
| 页面（gzip） | 约 12 KB（见 `tools/build_web.py` 输出） |
| 内部 RAM | httpd 任务栈 8 KB + 每连接少量缓冲 |
| 日志缓冲 | 16 KB（PSRAM，`CONFIG_APP_WEB_LOG_BYTES`） |
| SD 日志 | 8 KB 流缓冲 + 4 KB 写缓冲 + 4 KB 任务栈（全部 PSRAM） |
| cJSON 解析树/打印缓冲 | PSRAM（`app_json_mem_init()`，失败回退内部 RAM） |

### 17.3 管理令牌与安全边界

写操作、排障接口和包含私人数据的读接口默认需要鉴权：

| 接口 | 鉴权 |
|---|---|
| `GET /api/state` | 公开只读（不含秘密和日程内容） |
| `GET /api/logs`、`GET /api/sched`、`GET /api/sd`、`GET /api/sd/log` | Bearer 令牌 |
| `GET /api/config`、`POST /api/config` | Bearer 令牌 |
| `POST /api/sched`、`POST /api/ota`、`POST /api/reboot`、`DELETE /api/file`、`POST /api/calendar/ics/import` | Bearer 令牌 + Origin/Fetch-Site 检查 |
| `/api/wifi`、`/api/halt`、`/api/lsleeptest`、`/api/psrc`、`/api/pmtest`、`/api/ui`、`/api/lsleep`、`/api/wifiduty`、`/api/pmlock`、`/api/pmdump` | Bearer 令牌 + Origin/Fetch-Site 检查 |

令牌首次启动时由 `esp_random()` 生成 32 字节（64 位十六进制），存默认 NVS
命名空间 `appsec`，**只在首次生成时通过串口打印一次**：

```
[web] Admin token (generated once, keep it secret): <64 位十六进制>
```

这个打印用 `printf` 走 UART stdout，不经过 `log_capture`，所以不会出现在
`/api/logs` 里；也不会进入 `GET /api/state`、HTML 或 URL query。
浏览器把令牌放在 `sessionStorage`（关闭标签页即失效），请求头用
`Authorization: Bearer <token>`；401 时页面提示重新输入，不弹窗、不循环。

**秘密字段语义**：`GET /api/config` 只返回 `key_set` / `pass_set`。
`POST /api/config` 中字段省略、空串或含 `****` 的掩码表示保持旧值；JSON `null`
表示显式清除；其它字符串覆盖，长度超过字段容量直接 400（不静默截断）。
天气位置只接受 LocationID 或“纬度,经度”，Host、天气位置、MQTT 主题和主 NTP
服务器不能为空；备用 NTP 允许清空。`/api/wifiduty` 仅支持 `wake=1`，当前
modem-sleep 实现不支持 `period` / `window` 参数，提交时会明确返回 400。

页面仍是 HTTP（无 TLS），只适合家里/实验室的可信网络；需要公网访问请放到
HTTPS 反向代理后面。

**忘记令牌怎么办**：没有未认证的令牌重置接口。令牌在默认 NVS
（分区 `nvs`，offset `0x9000`，size `0x6000`）的命名空间 `appsec` / 键 `token`。
可以先备份、再只擦默认 NVS，从而保留 OTA 分区和 `sched2` 日程分区：

```powershell
# 1) 备份默认 NVS（含令牌 / WiFi / 天气配置）
python -m esptool --chip esp32s3 -p COMx read-flash 0x9000 0x6000 nvs_backup.bin

# 2) 只擦默认 NVS（不碰 sched2 / 旧 sched 日程分区和 ota_*）
python -m esptool --chip esp32s3 -p COMx erase-region 0x9000 0x6000

# 3) 重启设备，串口会打印新的 64 位令牌；WiFi/天气配置需要重新填写
# 4) 如需恢复旧配置（同时恢复旧令牌）：
python -m esptool --chip esp32s3 -p COMx write-flash 0x9000 nvs_backup.bin
```

`idf.py erase-flash` 是最后手段：它会清掉所有分区（包括日程），不是“无损重置”。
备份/恢复的是整个默认 NVS blob，不是单独导出令牌。

### 17.4 相关配置

```
CONFIG_APP_WEB_ENABLE      y       # 关掉就完全不编译这套东西
CONFIG_APP_WEB_PORT        80
CONFIG_APP_WEB_LOG_BYTES   16384   # 日志环形缓冲（PSRAM）
CONFIG_LWIP_MAX_SOCKETS    12      # httpd 4 客户端 + listener + MQTT/SNTP/HTTPS/DNS 余量
```

### 17.5 OTA 回滚与健康标记

`sdkconfig.defaults` 和当前 `sdkconfig` 都启用了：

```
CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y
```

本工程没有 factory 分区，只有 `ota_0` / `ota_1`。OTA 上传并
`esp_ota_set_boot_partition()` 后，新固件首次启动处于 `PENDING_VERIFY`：

1. `app_main` 完成默认 NVS、日程、显示/LVGL/UI、Wi-Fi 初始化、网页和后台任务创建，
   并确认关键阶段堆检查通过后调用 `ota_mark_healthy()`；任一管理通道或关键本地
   初始化失败都会保留回滚机会；
2. 只有当前运行分区确实是 `ESP_OTA_IMG_PENDING_VERIFY` 时才调用
   `esp_ota_mark_app_valid_cancel_rollback()`；普通启动不做无谓写操作；
3. 如果在 mark 之前崩溃/看门狗重启，bootloader 会回滚到上一个可用 slot；
4. OTA 上传 handler 只写镜像和切换 boot 分区，**绝不提前 mark**。

“健康”要求关键初始化成功，不要求 Wi-Fi 已连接或天气/NTP 已成功，避免无网环境让
新固件永远无法确认。**该回滚流程尚未在真机上做断电/崩溃注入实测**，以构建和
代码路径检查为准。

### 17.6 时区、RTC 与 SNTP

- `app_main` 在 `net_config_load()` 之后、读取 RTC 之前调用
  `net_apply_timezone(APP_TIMEZONE)`；它只做 `setenv("TZ") + tzset()`，
  不启动 SNTP，也不依赖 lwIP。
- PCF85063 保存的是**本地墙钟**；`bsp_rtc_load_into_system()` 用 `mktime()`、
  `bsp_rtc_sync_from_system()` 用 `localtime_r()`，两者都依赖同一个 TZ，
  因此读写一致，不会出现开机先差 8 小时、动画后再跳一次。
- SNTP 重新校时用 `esp_timer_get_time()` 的单调时间计算 6 小时（不是循环次数）；
  断网期间到期不会推进，恢复连接后立即补一次。
- SNTP 成功回调只置“需要回写 RTC”标志；`net_task` 在普通任务上下文消费该标志
  并调用 `bsp_rtc_sync_from_system()`。restart 后不会提前写旧时间。

### 17.7 ICS 导入的已知限制

- **不处理 TZID 的具体时区，也不处理夏令时**：`DTSTART;TZID=Asia/Shanghai` 之类
  一律当设备本地时间；只有结尾 `Z` 的 UTC 值会换算，换算用的是"当前时区偏移"
  （`off = mktime(gmtime(now)) - now`）。设备 TZ 固定 `CST-8`、无 DST，所以本地
  不会出错；把别的时区（或跨夏令时）的日历直接导进来会有固定偏移。
- 只实现 RRULE 子集（见 §2「Micro SD 文件存储」）。`YEARLY`、`BYDAY=±nMO`、
  `BYSETPOS`、`BYHOUR` 等一律整条 VEVENT 跳过并计入 `unsupported_rrule`，
  网页提示里的"跳过 M 条不支持"就是这个数。
- 展开窗口默认 90 天、夹取 7~180 天，窗口外的实例不导入；单次事件只在窗口内才导入。
- 最多 200 条（`SCHED_MAX_EVENTS`），先按日期+开始时间排序去重再截断，超出计入
  `dropped_cap`；跨天事件的 `end` 只能截到 `23:59`（日程模型没有日期偏移）。
- 超过 4MB 的 ICS 直接拒绝；单行（含折行拼接）超过 447 字节会被截断，异常长的
  `RRULE`/`SUMMARY` 可能因此变成"不支持"。
- 解析器不 malloc、状态放 `.bss`，**不可重入**（只由 httpd 任务同步调用）。
- `sched_event_t.title` 只有 40 字节（39 字符 + `\0`，既有 NVS schema，见
  `SCHED_TITLE_LEN`），ICS 里更长的 `SUMMARY` 会被截断；导入走 `utf8_copy()`，
  按 UTF-8 字符边界截断，不会切出半个汉字（网页 POST 的 `copy_str()` 是 `snprintf`
  按字节截断，极端长标题可能切在多字节字符中间，属于既有行为）。

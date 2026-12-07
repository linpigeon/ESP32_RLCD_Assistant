# 降低功耗方案（ESP32-S3 + ST7305 全反射屏）

> 目标：在不牺牲"时钟 + 天气 + 日程 + 电费"这四件事的前提下，把平均电流从
> 现在的 **60–100 mA** 降到 **20–30 mA（桌面常亮）** 或 **1–3 mA（电池模式）**。
>
> 本文所有电流数字都是**按器件手册与代码行为推算的区间**，不是实测值 ——
> §6 给了实测方法，建议先花半天测出基线，再按 §4 的顺序落地。

---

## 1. 结论先行

| 阶段 | 内容 | 预计平均电流 | 2000 mAh 续航 | 工作量 |
|---|---|---|---|---|
| 现状 | 无任何电源管理 | 60–100 mA | 20–33 h | — |
| 现状 + P0-1 | 已开 BT modem sleep | **约 65 mA** | 25–30 h | 已完成 |
| **P0** | 配置层：BT modem sleep、PM/DFS、WiFi listen interval、日志 | **20–35 mA** | 2.5–4 天 | 半天，主要风险在回归 |
| **P1** | 局部刷屏 + 刷新周期放宽 + 网页轮询降频 | 15–30 mA | 3–5 天 | 1–2 天 |
| **P2** | 电池模式：深睡周期唤醒 + 按键唤醒 | **1–3 mA** | **30–80 天** | 3–5 天，需要产品决策 |

**最大的三块钱**：① BLE 控制器 modem sleep 没开（`CONFIG_BT_CTRL_MODEM_SLEEP` 未选）；
② 没有电源管理，CPU 常跑 240 MHz（`CONFIG_PM_ENABLE` 未选）；③ 每秒整帧刷屏。

---

## 2. 现状审计（都能在代码里对上）

| 项 | 当前状态 | 位置 | 功耗影响 |
|---|---|---|---|
| CPU | **240 MHz 固定**，无 DFS、无 light sleep | `sdkconfig`: `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ=240`，`# CONFIG_PM_ENABLE is not set` | 25–40 mA |
| Tick | **1000 Hz**，无 tickless idle | `CONFIG_FREERTOS_HZ=1000` | 每秒 1000 次中断 |
| WiFi | `WIFI_PS_MIN_MODEM` ✅，但 `listen_interval` 用默认 1 | `net_services.c:210` | 15–30 mA |
| BLE 广播 | 100–150 ms 间隔 | `net_services.c:461` | — |
| **BLE 休眠** | **关闭** | `# CONFIG_BT_CTRL_MODEM_SLEEP is not set` | 15–35 mA |
| 显示 | ST7305，SPI **10 MHz**，**每次内容变化都整帧 15000 B** | `bsp_display.h:120`、`bsp_display.c:bsp_display_flush()` | 0.5–1.5 mA |
| LVGL 渲染 | `LV_DISPLAY_RENDER_MODE_FULL`，两块 **240 KB** 全屏缓冲（PSRAM） | `bsp_lvgl.c:284` | 每秒整屏渲染 |
| 秒 | 1 Hz 变化 + **250 ms** 定时器 | `view_clock.c:sec_timer_cb` | 每秒至少 1 次整帧刷新 |
| 传感器 | SHT30 10 s / 电池 ADC 30 s | `CONFIG_APP_SENSOR_INTERVAL_SEC=10` 等 | <0.1 mA |
| 网络 | 天气 30 min（TLS）、MQTT keepalive 60 s、SNTP 1 h | `Kconfig`、`electricity.c:169` | 少量尖峰 |
| 日志 | INFO 级 + 双控制台（UART + USB-Serial-JTAG） | `CONFIG_LOG_DEFAULT_LEVEL_INFO`、`binascii`… | 1–3 mA |
| 网页 | 打开页面时 `/api/state` **每 1 s**、`/api/logs` 每 2.5 s | `web/index.html:400` | 浏览器开着时显著 |
| PSRAM | Octal 80 MHz | `CONFIG_SPIRAM_MODE_OCT` | 3–8 mA |

---

## 3. 功耗模型（估算）

ESP32-S3 @3.3 V、25 ℃、WiFi 已连接（modem sleep DTIM=1）的典型值：

| 分项 | 电流 | 备注 |
|---|---|---|
| CPU + 系统（240 MHz） | 25–40 mA | 数据手册 240 MHz 双核活动值 |
| PSRAM（octal，LVGL 缓冲读写） | 3–8 mA | 每秒整屏渲染时偏上限 |
| WiFi（DTIM=1） | 15–30 mA | 与 AP 的 beacon/DTIM 强相关 |
| BLE 广播 100 ms（**modem sleep 关闭**） | 15–35 mA | 控制器不休眠，radio 基本常开 |
| 屏幕刷新（1 次/秒整帧） | 0.5–1.5 mA | 12 ms SPI + 面板更新电流 |
| 传感器 / ADC / RTC | <0.1 mA | 可忽略 |
| **合计** | **60–100 mA** | |

反过来看：面板本身是**全反射存储型**（ST7305），图像保持**不耗电**，所以
"少刷一次屏"省的不是屏，而是 **CPU + SPI + 升压电路** 的那一段。

---

## 4. 方案清单（按性价比排序）

### P0-1 打开 BLE 控制器的 modem sleep（最高优先）——**已落地（2026-10-20）**

```ini
CONFIG_BT_CTRL_MODEM_SLEEP=y
CONFIG_BT_CTRL_MODEM_SLEEP_MODE_1=y
CONFIG_BT_CTRL_LPCLK_SEL_MAIN_XTAL=y     # 低功耗时钟用主晶振
```

生效判据（构建后看 `sdkconfig`）：

```
CONFIG_BT_CTRL_SLEEP_MODE_EFF=1        # 原来是 0
CONFIG_BT_CTRL_SLEEP_CLOCK_EFF=1       # 原来是 0（= 没选低功耗时钟）
```

- 预计 **-20~-35 mA**（网页卡片上的「蓝牙广播」从 25 mA 变 1.5 mA）。
- **为什么用主晶振而不是内部 136 kHz RC**：
  RC 的精度差于 500 ppm，BLE 事件对齐会抖，广播容易丢；
  主晶振精度好，而且**兼容以后一并开 DFS / light sleep**（RC 那档在 light sleep 下不可用）。
  代价只是睡眠期间主晶振继续工作，多几十 µA。
- 风险：与 WiFi 共用射频时偶发广播间隔抖动。回归清单：
  1. 手机连续扫描 30 分钟，设备应始终可见；
  2. 网页开着 + 蓝牙同时工作 10 分钟，页面不卡、广播不掉；
  3. 串口看有没有 `BT_HCI` / `coex` 相关 error。
- 代码侧无改动（modem sleep 由控制器自动调度）。

### P0-2 打开电源管理（PM + DFS + tickless idle）

```diff
- # CONFIG_PM_ENABLE is not set
+ CONFIG_PM_ENABLE=y
+ CONFIG_PM_DFS_INIT_AUTO=y
+ CONFIG_FREERTOS_USE_TICKLESS_IDLE=y
+ CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ_80=y   # 上限仍可在 max_freq 里给 240
```

```c
/* main.c 初始化末尾 */
esp_pm_config_t pm = {
    .max_freq_mhz = 240,      /* 刷屏 / TLS 时用满 */
    .min_freq_mhz = 80,       /* 空闲降到 80 MHz */
    .light_sleep_enable = true,
};
ESP_ERROR_CHECK(esp_pm_configure(&pm));
```

- 预计 **-12~-18 mA**（空闲降到 80 MHz + 事件间 light sleep）。
- 风险与必查项：
  1. **SPI/LCD**：`esp_lcd` 的 SPI 传输会在 PM 下自动加锁，但 **PSRAM 在 light sleep
     时需要进 half-sleep**（`CONFIG_PM_SLP_SPIRAM_HALFSLEEP_ENABLED=y` 已开，
     退出等待 150 µs），LVGL 的双缓冲在 PSRAM 里 → 若出现花屏/撕裂，先把
     `light_sleep_enable` 关掉只保留 DFS。
  2. **WiFi**：light sleep 与 WiFi 共存由 IDF 处理，但 MQTT/网页延迟会变大（可接受）。
  3. `esp_timer` 精度不受影响（PM 下会自动加锁）。
- 建议先只上 DFS（`light_sleep_enable=false`）验证一天，再打开 light sleep。

### P0-3 WiFi 省电档位与 DTIM

```c
/* net_services.c:210 附近 */
ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_ps(WIFI_PS_MAX_MODEM));

wifi_config_t cfg = {0};
ESP_ERROR_CHECK(esp_wifi_get_config(WIFI_IF_STA, &cfg));
cfg.sta.listen_interval = 3;          /* 3 个 beacon 才醒一次（约 300 ms） */
ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
```

- 预计 **-5~-12 mA**（取决于 AP 的 DTIM 配置）。
- 代价：云端下发（电费 MQTT）延迟变大、网页首包慢 0.2–0.5 s。
- 需要切换 `WIFI_PS_MAX_MODEM` 后重新 `esp_wifi_connect()` 生效。

### P0-4 日志与调试口

```diff
- CONFIG_LOG_DEFAULT_LEVEL_INFO=y
+ CONFIG_LOG_DEFAULT_LEVEL_WARN=y
- CONFIG_ESP_CONSOLE_SECONDARY_USB_SERIAL_JTAG=y
+ CONFIG_ESP_CONSOLE_SECONDARY_NONE=y
```

- 预计 **-1~-3 mA**（USB-Serial-JTAG 外设与 USB PHY 常开）。
- 注意：关掉次要控制台后，USB 口就看不到日志了，调试时临时改回来。

### P0-5 BLE 广播间隔 / 按需广播

```c
.adv_int_min = 0x0320,   /* 500 ms */
.adv_int_max = 0x0640,   /* 1000 ms */
```

- 预计 **-1~-3 mA**（配合 P0-1 后收益变小，但仍值得）。
- 更彻底：默认**不广播**，长按 BOOT 3 秒才广播 2 分钟（配网模式）。
  省得最多，但改变了配网交互，需要单独一轮设计。

### P1-1 局部刷屏（收益最"干净"的一条）

现在 `lvgl_flush_cb()` 把脏区写进 1bpp 帧缓冲后，**无条件**
`bsp_display_flush()` 发整帧 15000 B + 面板整屏更新。改成窗口写：

```c
/* bsp_display.h 增加 */
esp_err_t bsp_display_flush_area(int x0, int y0, int x1, int y1);
```

```c
/* 1) LVGL 侧：脏区并集 */
static lv_area_t s_dirty;
/* 在 flush_cb 里累积 area，最后一帧时： */
bsp_display_flush_area(s_dirty.x1, s_dirty.y1, s_dirty.x2, s_dirty.y2);
```

```c
/* 2) 驱动侧：只发这一块的窗口 + 数据 */
rlcd_cmd(0x2A); /* 起始列 16bit */ ... 0x2B 行 ... 0x2C
/* 逐行 tx_color(窗口宽度字节)，行偏移按 RLCD_FB 的 stride 算 */
```

- 收益：秒数字变化时从 **15 KB → 约 32 B**，SPI 时间从 12 ms 降到 ~0.05 ms，
  面板只更新那一小块。
- 同时把 LVGL 改成 `LV_DISPLAY_RENDER_MODE_PARTIAL`（缓冲 1/10 屏即可，
  PSRAM 上省 400 KB、每次渲染只画脏区）。
- 风险：ST7305 的窗口寻址与 `rlcd_pixel()` 的行列映射必须一致（现有映射
  已经过 9 张自检图案验证，改窗口时先用自检图案 0/1 对各区域写入验证）。
  另有 **残影**：相邻小块反复更新会积累，建议每 N 次局部刷新做一次整屏重绘。

### P1-2 秒的刷新策略

- 去掉 250 ms 独立定时器，把秒并进 1 Hz 主刷新（秒数只在整秒变化，250 ms
  定时器纯属浪费唤醒）。
- 或者：`--battery` 模式下**不显示秒**（省掉每秒一次刷新）。

### P1-3 采样与网络周期放宽

```diff
- CONFIG_APP_SENSOR_INTERVAL_SEC=10     + 60
- CONFIG_APP_BATTERY_INTERVAL_SEC=30    + 120
- CONFIG_APP_WEATHER_INTERVAL_MIN=30    + 60
```
MQTT `keepalive_s` 60 → 300（`electricity.c:169`）。

- 收益小（主要省掉 TLS 握手尖峰），但对电池模式很关键：TLS 握手 1–2 s
  在 100+ mA 上，每次刷新约等于 3 分钟待机。

### P1-4 网页轮询降频 + 后台停轮询

```diff
- setInterval(refreshState, 1000);
+ setInterval(refreshState, 5000);
+ document.addEventListener('visibilitychange', ...);  // 隐藏时停掉
```

浏览器开着时每秒一次 `/api/state` 会把 WiFi 从 DTIM 睡眠里拽出来，实测能差 10 mA 以上。

### P2-1 电池模式：深睡周期唤醒（唯一能把平均电流压到 1–3 mA 的路）

```
开机 → 联网一次校时/取天气/取电费 → 渲染 → 深睡 60 s
     ↑                                          ↓
     └──────────── 按键 (EXT1) / 定时器唤醒 ─────┘
```

- 深睡电流 **10–20 µA**，画面由 ST7305 自己保持（不耗电）。
- 每次唤醒成本：重启 + 联网 ≈ 2–3 s × 100 mA ≈ 0.25 mAh；
  60 s 周期 → 平均 **0.4–1.5 mA**；5 min 周期 → **0.1–0.4 mA**。
- 必须解决的三件事：
  1. **时间**：深睡用 RTC 定时器，RC_SLOW 漂移约 ±5% → 每次唤醒都需要
     SNTP（会引入 2 s 的联网），或外挂 32.768 kHz 晶振（板上是否有待确认）。
  2. **按键**：`esp_sleep_enable_ext1_wakeup()`，按键唤醒后要区分"看一眼"
     和"操作"，并给 10 s 的活动窗口。
  3. **配网/网页**：只有活动窗口中可用；需要 UI 上明确提示（比如状态栏
     的服务灯变成"休眠中"）。
- 另一个折中：**定时器 + 轻睡**（light sleep 保 RAM，唤醒 20 ms 级），
  代价是 WiFi 必须断开（light sleep 期间不能保持关联），每次都要重连。

---

## 5. 建议落地顺序

1. **今天**：P0-1（BT modem sleep）单独一次烧写 → 用 §6 的方法测 10 分钟平均电流，
   确认 BLE 配网仍正常。这一条通常是收益最大、代价最小的。
2. **接着**：P0-4（日志）+ P1-3（周期）+ P1-4（网页轮询），这三条零风险。
3. **然后**：P0-2 先只上 DFS，观察一天（重点看花屏/撕裂），再开 light sleep。
4. **再**：P0-3 WiFi 档位（这条会影响网页/云端延迟，放在能接受时再上）。
5. **最后**：P1-1 局部刷屏（工作量大，但能让"显示秒"几乎免费）。
6. **是否做 P2 取决于产品定位**：常插 USB → 做完 1–5 就够；要靠电池撑月 →
   P2 是唯一出路，且要接受"屏幕每秒跳一次、网页/BLE 只在活动窗口可用"。

---

## 6. 怎么测（要有数字才能决策）

**方法 A：板上电池 ADC（零成本）**
现在 30 s 采一次电压。把采样周期改成 60 s、电压写进日志环，跑 6–12 小时，
用两次电压差 + 电池容量估平均电流。缺点是锂电池中段电压平坦，误差 20–30%。

**方法 B：INA219/INA226 串在电池正极（推荐）**
I2C 已有总线，接一个 INA219（约 5 元），在固件里加个 1 s 采样的模块，
把 `mA` 打进网页控制台。这样能直接看到**每一项**的真实功耗：
逐项关掉 BLE / WiFi / 刷屏，看差值，模型的估算立刻变成实测。

**方法 C：USB 电流表**
只在 USB 供电时可以量（此时电池不放电），适合快速 A/B。

建议至少做 B。有了实测，"BT modem sleep 到底省 15 还是 35 mA""局部刷屏值不值"
这类问题就不用猜了。

---

## 7. 风险清单（改之前先看）

| 改动 | 主要风险 | 回归方法 |
|---|---|---|
| BT modem sleep | WiFi/BLE 共存抖动，广播偶尔丢 | 手机连续扫 30 分钟；网页 + 蓝牙同时用 |
| PM + light sleep | 花屏/撕裂（PSRAM half-sleep）、SPI 时序 | 连续刷屏 1 小时看残影；开关 WiFi 反复切换 |
| WiFi MAX_MODEM + listen_interval | 网页慢、MQTT 下发延迟、NTP 超时 | 网页首屏 < 3 s；电费推送延迟 < 10 s |
| 局部刷屏 | 窗口映射错位、残影累积 | 自检图案 0/1/4；连续局部刷新 1 小时后全屏重绘对比 |
| 深睡模式 | 时间漂移、按键响应、网页不可用 | 静置 24 h 对比网络授时；按键 100 次全部唤醒 |

---

## 8. 实测结论（2026-10-20，真机网页数据）

网页「功耗估算」卡片上线后，第一次测到的真实分布：

```
69.5 mA   CPU 0%（当时算错了）· 240 MHz · 刷屏 1/s（占空 0%）
CPU / 系统 34.0 · Wi-Fi 18.0 · 蓝牙广播 1.5 · 屏幕刷新 8.0 · PSRAM 5.0 · 其它 3.0
CPU 占用：lvgl 19.9% · wifi 1.7% · httpd 1.6% · esp_timer 1.4% · tcpip 0.8%
```

**结论一：CPU 的大头就是 lvgl —— 19.9%，是第二名的 11 倍，而且是单核跑满的 20%。**
其余（WiFi 协议栈、httpd、esp_timer、lwIP）加起来不到 6%。

**结论二：屏幕刷新本身几乎是免费的，贵的是"画"。**
`刷屏 1/s` 但渲染 `199 ms/帧`：SPI 走 DMA 是异步的（函数返回时传输才刚开始），
真正耗时的是 LVGL 在 CPU 上把 400×300 整屏重画一遍
（`LV_DISPLAY_RENDER_MODE_FULL` + 两块 240 KB 的 PSRAM 缓冲，每次 12 万像素）。
所以"加秒针"把 CPU 从 ~2% 推到 ~20%，原因不是 SPI，而是整屏重绘的频率从 1 次/分变成 1 次/秒。

**结论三：下面的两个显示错误已修**
- `CPU 0%`：双核的 IDLE runtime 之和每秒涨 `2×dt`，分母漏乘核数 → 负载恒为 0；
- `刷屏占空 0%`：DMA 异步导致"耗时"≈0，改成按"每次整帧 540 mA·ms"折算。

**结论四：验明了 P1-1（局部刷屏）的收益面**：把每秒的整屏渲染换成只画脏区，
渲染耗时能从 199 ms 掉到个位数 ms，CPU 从 13%（双核合计）降到 ~3%。

---

## 9. DFS（主频随负载变化）可行性结论

**问题**：CPU 主频能不能随负载动态变化？

**答案**：能，但 ESP-IDF 的机制不是"按负载"，而是"按 PM 锁"。

### 9.1 机制（读 `esp_pm/pm_impl.c` 得到）

```
esp_pm_impl_switch_mode(mode, LOCK/UNLOCK)
    → get_lowest_allowed_mode()      // 当前所有锁允许的最低模式
    → do_switch(new_mode)            // 改频点（80/160/240）
```

- 没人持锁 → 降到 `min_freq_mhz`；
- 谁需要高频率，谁就 `esp_pm_lock_acquire(ESP_PM_CPU_FREQ_MAX / APB_FREQ_MAX)`；
- **不存在"CPU 忙就自动升频"**：一个满负荷但不持锁的任务会一直跑在最低频。

### 9.2 之前担心的两个前提，都不成立

| 担心 | 实际 |
|---|---|
| 双核 FreeRTOS 不支持 PM | **支持**。`PM_ENABLE` 依赖的是 `!FREERTOS_SMP`，而 `FREERTOS_SMP` 是 **ESP32 专属的实验性 Amazon SMP 内核**（`depends on IDF_TARGET_ESP32`），跟 S3 的"双核普通内核"不是一回事。S3 上 `PM_ENABLE` 正常编译通过。 |
| PSRAM 不能配 DFS | 没有硬约束。S3 的 80/160/240 都能切，PSRAM 仍是 80 MHz；只要下限不低于 80 MHz 就不会踩时序。 |

### 9.3 实际接法（已落地）

```c
/* main.c：所有任务起来之后 */
esp_pm_config_t cfg = { .max_freq_mhz = 240, .min_freq_mhz = 80,
                        .light_sleep_enable = false };
esp_pm_configure(&cfg);
```

```c
/* bsp_lvgl.c：渲染前后持锁，带滞回 */
if (!held) { esp_pm_lock_acquire(lvgl_lock); held = true; }
dt = lv_timer_handler();
if (dt < 1ms && held) { esp_pm_lock_release(lvgl_lock); held = false; }  // 空转就放锁
```

- 渲染那一帧（~200 ms）跑 240 MHz；
- 其余时间（每秒剩下的 800 ms）掉到 80 MHz；
- WiFi / BLE / SPI 驱动自己持锁，它们干活时频率自动上去。

配置：`CONFIG_PM_ENABLE=y`、`CONFIG_PM_DFS_INIT_AUTO=n`（自己 `esp_pm_configure`）、
`CONFIG_FREERTOS_USE_TICKLESS_IDLE=n`（先不碰 light sleep）。

### 9.4 预期与风险

| 项 | 说明 |
|---|---|
| 预期收益 | CPU 空载 34 mA（240 MHz）→ 20 mA（80 MHz），按"每秒 20% 时间在 240"折算约 **-11 mA** |
| 网页可观测 | 卡片副标题会显示 `240 MHz（DFS 80~240 动态，现在 xxx）`，多刷几次能看到频率在变 |
| 风险 1 | 渲染若不持锁会慢 3 倍（600 ms/帧），所以锁必须留住；`bsp_lvgl.c` 里已有滞回逻辑 |
| 风险 2 | 频率切换有 ~100 µs 开销 + 关中断窗口，PWM/ADC 采样精度可能受轻微影响（本项目无 PWM） |
| 风险 3 | TLS 握手（天气刷新）不持锁，会在 80 MHz 下多花 2~3 倍时间；可接受（30 分钟一次） |
| 回退 | 删 `CONFIG_PM_ENABLE=y` 一行即可，代码里 `pm_ctl_start()` 会走空实现 |

### 9.5 还没做的一步：light sleep

`light_sleep_enable = true` 能再省 10~15 mA，但需要：
`CONFIG_FREERTOS_USE_TICKLESS_IDLE=y` + PSRAM half-sleep（`PM_SLP_SPIRAM_HALFSLEEP_ENABLED` 已开）
+ 确认 LVGL 的双缓冲与 SPI DMA 在进出 sleep 时不撕裂。
建议在 P1-1（局部刷屏）之后再上，那时渲染时间短，sleep 窗口更长、收益更明显。
### 9.6 实测：主频降不下来 —— 是蓝牙控制器拿着锁

真机跑了 1 小时，卡片一直显示 `240 MHz（DFS 80~240 动态，现在 240）`。
查 IDF 源码定位到 `components/bt/porting_btdm/controller/btdm_common/src/btdm_lp.c`：

```c
rc = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "bt", &s_pm_lock);   // :390
...
void btdm_lp_reset(bool enable_stage) {
    if (enable_stage) {
        esp_pm_lock_acquire(s_pm_lock);       // :443  ← 打开蓝牙时拿锁
        ...
    } else {
        if (s_bt_active) {
            esp_pm_lock_release(s_pm_lock);   // :459  ← 只有关掉蓝牙才放
        }
    }
}
```

也就是说：**只要 `esp_bt_controller_enable()` 过，CPU 就被钉在 240 MHz**，
和有没有连接、广播间隔多长都无关。WiFi 那边拿的是 `ESP_PM_APB_FREQ_MAX`
（`wifi_init.c:502`），只影响 APB 不影响 CPU 降频，不是它的问题。

**处置：BLE 改成默认不启动。**

```ini
# CONFIG_APP_BLE_ENABLE is not set      ← 新增开关，默认关
```

- 收益：CPU 能真正降到 80 MHz（约 −11 mA）+ BLE 本身（约 −1.5 mA），
  另外**少占 220 KB Flash**（0x253850 → 0x21b7d0，分区余量 42% → 47%）；
- 代价：不再广播 `RLCD-Assistant`（本来也没有 GATT 服务，手机连上来读不到东西）；
- 需要 BLE 时在 menuconfig 打开 `CONFIG_APP_BLE_ENABLE`，接受 240 MHz 的代价。

**由此得到的经验**：ESP32-S3 上"开蓝牙"和"CPU 降频"是互斥的。
如果以后要"按需开蓝牙"，得做成运行时开关（用的时候 `esp_bt_controller_enable`，
用完 `disable` 把锁放掉），而不是让它常驻。
### 9.7 第二轮：关掉蓝牙后仍然是 240 MHz —— tick 中断在把锁抢回去

关掉 BLE（`CONFIG_APP_BLE_ENABLE=n`）后，卡片仍显示 `现在 240`。
继续读 `esp_pm/pm_impl.c`，发现还有一对**每个核一把**的锁：

```c
/* esp_pm_impl_init() */
esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "rtos0", &s_rtos_lock_handle[0]);
esp_pm_lock_acquire(s_rtos_lock_handle[0]);          // 开机就持有
#if CONFIG_FREERTOS_NUMBER_OF_CORES == 2
esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "rtos1", &s_rtos_lock_handle[1]);
esp_pm_lock_acquire(s_rtos_lock_handle[1]);
#endif

/* 只有 idle 任务里才放 */
void esp_pm_impl_idle_hook(void)   { ... esp_pm_lock_release(s_rtos_lock_handle[core_id]); ... }
/* 任何中断又会拿回去 */
void esp_pm_impl_isr_hook(void)    { ... leave_idle(); ... }   // leave_idle 里再 acquire
```

结论：**CPU 只有在"空闲任务正在跑"的那段时间才允许降频**。
而 `CONFIG_FREERTOS_HZ=1000` + 没有 tickless 时，每秒有 1000 次 tick 中断，
每次中断都会把锁拿回去 —— 频率根本站不住 80 MHz，采样抓到的自然永远是 240。

**处置：打开 `CONFIG_FREERTOS_USE_TICKLESS_IDLE=y`。**

```ini
CONFIG_PM_ENABLE=y
CONFIG_FREERTOS_USE_TICKLESS_IDLE=y          # ← 本轮新增
```

tickless 之后，没有到期定时器时就不再有 1 kHz 的 tick 中断，
CPU 能在两次事件之间（最长 1 秒）真正停在 80 MHz；
`light_sleep_enable` 仍然是 false，所以不会进出 light sleep（那是下一步）。

**同时加了观测手段**：卡片副标题改成
`240 MHz（DFS 80~240，窗口内 80~240）` —— 后两个数是一个采样窗口内
实际读到的最高/最低频率。只要窗口内出现过 80，就说明 DFS 真的在工作。

### 9.8 排查顺序（下次再遇到"频率不降"照这个走）

1. `esp_clk_cpu_freq()` 读到的值 → 确认不是显示问题；
2. 有没有子系统常驻持锁：**BLE 控制器**（`btdm_lp.c:390` CPU_FREQ_MAX）最常见；
3. `CONFIG_FREERTOS_USE_TICKLESS_IDLE` 是否打开（否则 rtos0/rtos1 每秒被抢 1000 次）；
4. 有没有我们自己的锁没释放（`bsp_lvgl.c` 的滞回逻辑）；
5. 还不行就开 `CONFIG_PM_PROFILING=y` + `esp_pm_dump_locks()` 把持锁清单打出来。
### 9.9 第三轮：tickless 之后仍是 240 —— 用「每核空闲 + 一键放锁」定位

打开 tickless 后窗口内仍是 `240~240`，说明**两块锁里至少有一把一直没放**。
但从锁的使用方来看只剩三种可能：`rtos0`（核 0 的 idle 没跑到）、`rtos1`（核 1 同样）、
或者我们自己的 LVGL 锁。为了不再靠猜，加了两样东西：

**① 每核空闲比例**（卡片末尾）

```
CPU 占用（双核合计）：lvgl 9.9% · … ｜ 空闲 核0 42% · 核1 88%
```

`esp_pm` 的 `rtos0/rtos1` 只在**该核的 idle 任务里**释放，所以：
- 某个核的空闲 ≈ 0% ⇒ 那个核从不进 idle ⇒ 它的锁一直握着 ⇒ 整片 CPU 不会降频；
- 两个核都有明显空闲、频率却还是 240 ⇒ 不是这两把锁，那就是我们自己的锁或别的驱动。

**② 一键释放 LVGL 高频锁**（卡片底部按钮 → `GET /api/pmlock?on=0`）

渲染期间持 `ESP_PM_CPU_FREQ_MAX` 是为了让整屏绘制跑在 240 MHz。
点一下关掉，如果频率立刻掉到 80，就说明锁在我们这边（滞回逻辑没放锁）；
如果还是 240，就把它排除了，继续查 `rtos0/rtos1` 对应的核。

**③ 串口日志每 5 秒一行**

```
I (12xxx) app: 主频 240 MHz（上限 240 / 下限 80），渲染累计 42 次 4300 ms
```

网页「运行日志」里能直接看到，用来确认"降频到底发生在哪个时间点"。
### 9.10 第四轮：开机探针证明"跟外设无关"

把 `esp_pm_configure()` 提前到显示初始化之前，并在每个阶段后打一行主频。真机日志：

```
I (1258) pm: Frequency switching config: CPU_MAX: 240, APB_MAX: 80, APB_MIN: 80, Light sleep: DISABLED
I (1267) pm: CPU 频率策略: 固定 240 MHz（插电不用 DFS），light sleep 关闭
I (2773) app: [DFS 自检] 空系统静置 1.5 s 后主频 = 240 MHz（下限 80）
I (3114) app: [主频探针 4_显示后] 240 MHz
I (3193) app: [主频探针 5_LVGL后] 240 MHz
...
I (3833) app: [主频探针 全部就绪] 240 MHz
```

**关键在第三行**：那时显示、LVGL、WiFi、BLE 都还没初始化，整机只有 `app_main`
阻塞在 `vTaskDelay(1500)`，两个核都在跑 idle —— 频率仍然是 240。

结论：**不是外设持锁，而是 `esp_pm` 自己的 `rtos0/rtos1` 没被释放**
（它们只在 `esp_pm_impl_idle_hook()` 里释放，而该函数由
`esp_vApplicationIdleHook()` 调用）。

> 顺带排除一个测量疑点：S3 的 `rtc_clk_cpu_freq_to_pll_mhz()`（240↔80 走这条）
> 会调用 `esp_rom_set_cpu_ticks_per_us()`（`esp32s3/rtc_clk.c:237`），
> 所以 `esp_clk_cpu_freq()` 读到的是真实频率，不是缓存值。

### 9.11 下一轮判据：idle 钩子计数器

日志每 5 秒那行现在多了两个计数：

```
I (8824) app: 主频 240 MHz（上限 240 / 下限 80），idle 钩子 核0=? 核1=?，渲染累计 37 次 3964 ms
```

| 计数 | 含义 | 下一步 |
|---|---|---|
| 都是 0 | idle 钩子链根本没执行 ⇒ rtos 锁永远不释放 | 查 `esp_vApplicationIdleHook` 的链接/裁剪，或直接用 `esp_pm_impl` 私有接口在别处释放（不推荐）；更现实的是放弃 DFS，改固定低频 |
| 有增长、频率仍 240 | idle 钩子跑了但 `do_switch` 没生效 | 开 `CONFIG_PM_PROFILING=y` 打印 `esp_pm_dump_locks()`，看 `s_mode_mask` 卡在哪个模式 |

### 9.12 另一条更快的路：不依赖 DFS 的固定低频

即使 DFS 走不通，也还有一条**零风险**的降频路线：

1. 先做 P1-1（局部刷屏）——把每秒 2 次、每次 103 ms 的整屏重绘改成只画脏区；
2. 渲染降到几 ms 之后，把 `CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ` 从 240 改 80（或 160）；
3. 收益约 **−11 mA**（240→80 的空载差），和 DFS 的目标一样，但不需要任何运行时机制。

换句话说：**先让 CPU 不用那么忙，再谈给它降频**。眼下的 240 MHz 有 2/3 是在为
"每秒两次整屏重绘"买单。
### 9.13 第五轮：idle 钩子确实在跑，可频率还是 240

真机日志（每 5 秒一行，括号里是增量）：

```
主频 240 MHz，idle 钩子 核0=8225 核1=3510
主频 240 MHz，idle 钩子 核0=15754 核1=7492      ← 5 秒 +7529 / +3982
主频 240 MHz，idle 钩子 核0=23256 核1=11482     ← 5 秒 +7502 / +3990
```

两个核每秒各进入 idle 约 1500 / 800 次，说明 **idle 钩子链是通的**
（`esp_pm_impl_idle_hook()` 就在它后面几行被调用）。但仍然 240 MHz。

于是只剩两种可能：

| 可能 | 判据 |
|---|---|
| A. `esp_pm_impl_idle_hook()` 里的 `esp_pm_lock_release()` 没生效（`s_core_idle[]` 状态机问题，或 `leave_idle()` 立刻又把锁抢回去） | 开 `CONFIG_PM_PROFILING` 后 dump 里 **APB_MIN 的时间为 0** |
| B. 模式切了，但频率没跟着变（`do_switch` 被跳过 / 时钟没真正切） | dump 里 **APB_MIN 有大把时间，但 CPU_freq 列仍是 240** |

### 9.14 已加的最后一件工具：PM dump

`CONFIG_PM_PROFILING=y`，并加了 `pm_ctl_dump()`：用 `open_memstream` 把
`esp_pm_impl_dump_stats()` + `esp_pm_dump_locks()` 的输出抓进内存，再用
`ESP_LOGI` 打出来（这样网页「运行日志」也能看到，不必接串口）。

触发方式：

1. **开机约 20 秒自动打一次**（`stack_monitor_task` 第 4 轮）；
2. **网页 `GET /api/pmdump`** 随时再打一次。

预期输出形如：

```
===== PM 状态 =====
Mode stats:
Mode      CPU_freq   Time(us)   Time(%)
APB_MIN   80         1234567    12.3
APB_MAX   80         0          0.0
CPU_MAX   240        8765432    87.7
Lock bt: ...
===== end =====
```

拿到这段就能一锤定音：

- `APB_MIN Time = 0` → 锁压根没放（A），接下来在 `leave_idle/idle_hook` 那对函数上做文章；
- `APB_MIN Time > 0` 但 `CPU_freq` 列写 80、`esp_clk_cpu_freq()` 仍报 240 → 是**频率切换没落到时钟**（B），要查 `do_switch` / MSPI 同步；
- 顺便还能看出哪把锁最占时间（`esp_pm_dump_locks` 里有每把锁的持有次数与时长）。
### 9.15 真相：DFS 一直是好的，是**采样**骗了我们

开着 `PM_PROFILING` 跑 20 秒后 dump 出来的模式统计：

```
Mode      CPU_freq    Time(us)    Time(%)
APB_MIN   80 M        8778119     38 %
APB_MAX   80 M        1326262     5  %
CPU_MAX   240M        12632311    55 %
```

**38% + 5% = 43% 的时间 CPU 就在 80 MHz**。也就是说 `esp_pm`、tickless、
idle 钩子、我们的锁——整条链路都是好的。

之前一直显示 240，是**采样点的锅**：`esp_clk_cpu_freq()` 是在
`/api/state` 的处理函数里读的，而那一刻 httpd 正在收数据、WiFi 正在活动、
大概率还叠着一次渲染 —— 采样专挑设备最忙的瞬间，自然永远是 240。

**修法：换采样点。**

```c
/* sensors 任务每秒醒一次，不碰网络也不碰渲染 */
pm_ctl_sample_tick();          // 记录 esp_clk_cpu_freq()
...
int mhz = pm_ctl_sampled_mhz(); // 功耗模型读这个，而不是现场采
```

**顺带修掉 CPU_MAX 的 55%**：原来的 LVGL 持锁带滞回（画完还继续持，
等下一次空闲调用才放），每次多占约 30 ms 的 240 MHz。改成"一次 handler
调用一进一出"，240 只覆盖真正绘制的那 ~100 ms。
预计 CPU_MAX 占比会从 55% 降到 25% 上下（两次渲染/秒 × 100 ms + WiFi 尖峰）。

### 9.16 这一系列的教训（写给未来的自己）

1. **先怀疑测量，再怀疑机制**：五次排查里有三次是"读数"或"采样时机"的问题，
   真正的机制问题只有 BLE 持锁那一次；
2. **`esp_pm_dump_stats()` 是最有价值的工具**：它直接给出"每个档位待了多久"，
   比任何推理都快 —— 早一点开 `CONFIG_PM_PROFILING` 能省两轮；
3. PM 的调频是**按锁**而不是按负载：谁需要高频谁持锁，空闲自动降档；
4. 想验证"降频有没有发生"，看 `Time(%)` 而不是瞬时的 `esp_clk_cpu_freq()`。
### 9.17 真机实测（2026-10-20，自己接板子测）

**结论：DFS 是工作的，平均主频 ~160 MHz（不是 240）。**

`/api/pmdump` 的原始输出（23.8 秒窗口）：

```
Mode      CPU_freq    Time(us)    Time(%)
APB_MIN   80 M        8725124     38 %
APB_MAX   80 M        2779823     12 %
CPU_MAX   240M       11198574     49 %

Lock stats:
Name            Type            Active  Total_count  Time(us)   Time(%)
wifi            APB_FREQ_MAX    0       144          5075622    23 %
lvgl            CPU_FREQ_MAX    0       427          4772359    21 %
spi_master      APB_FREQ_MAX    0       385          622030     3  %
rtos1           CPU_FREQ_MAX    0       18604        6656026    30 %
rtos0           CPU_FREQ_MAX    0       31290        5040875    23 %
```

即 **50% 时间在 80 MHz、49% 在 240 MHz，时间加权平均 ≈ 160 MHz**。
之前一直显示 240 纯粹是"在任务里采瞬时值"的观测者效应
（任何任务被唤醒时，中断都先拿回 rtos 锁 → 那一刻必然是 240）。

**A/B 实验（运行时关掉 LVGL 的高频锁，20 秒后对比）**

| | 平均主频 |
|---|---|
| LVGL 锁 开 | 153~161 MHz |
| LVGL 锁 关 | 149 MHz |

只差 ~4 MHz —— 说明 **CPU 大部分 240 时间不是我们自己的锁造成的**，
而是 `rtos0/rtos1`（"至少一个核没在 idle"）。

**已经落地并验证的三件事**

1. **秒针并入 1 Hz 主刷新**：渲染从 2 次/秒降到 1 次/秒（`渲染累计` 每 5 秒 +5 而不是 +10），
   少了一半整屏重绘；
2. **卡片改成"平均主频 + 档位占比"**：`平均 162 MHz（80M 档 47% · 240M 档 51%）`，
   不再显示会骗人的瞬时值；
3. **修掉一个静默 bug**：`WEB_MAX_URI_HANDLERS=12` 而实际注册了 13 个 URI，
   最后注册的 `/api/pmdump` 被 httpd 静默丢弃（表现就是 404）。
   现在上限提到 16，并且三个单独注册的 handler 都会打失败日志。

**剩下的 49% 在 240 MHz 怎么来的**

- `rtos1` 30%：核 1 跑 LVGL 任务（`lv_timer_handler()` 平均 8~11ms/趟）；
- `rtos0` 23%：核 0 的 WiFi 任务（DTIM=1，每 102ms 醒一次）；
- `lvgl` 21%：我们自己在 handler 前后持锁的时间。

两条核都在忙的时间是并集，所以 49% 这个数看着比单项大。
**要把这 49% 压下去，只能减少"核被占用"的时间** —— 也就是 P1-1 局部刷屏：
把每帧 100ms 的整屏重绘换成只画秒针那一小块（预计降到个位数 ms），
核 1 的占用能从 30% 掉到 10% 以内，平均主频会明显往 80 靠。
### 9.18 P1-1 落地：PARTIAL 渲染 + 周条去抖（真机实测）

**改动一：LVGL 换 PARTIAL 渲染**

```c
/* 原来是 FULL：两块 240KB 全屏缓冲（PSRAM），任何一处变化都要重画 400x300 */
#define DRAW_BUF_LINES   40
#define DRAW_BUF_BYTES   (RLCD_W * DRAW_BUF_LINES * 2)      /* 32000 */
lv_display_set_buffers(disp, buf1, buf2, DRAW_BUF_BYTES, LV_DISPLAY_RENDER_MODE_PARTIAL);
```

缓冲还顺手从 PSRAM 挪进了**内部 RAM**（地址 0x3FCCxxxx），逐像素绘制快一个量级，
PSRAM 也省下 480KB。

**改动二：周条不再每秒重设样式**

`update_week_strip()` 原来每秒无条件对 21 个对象调 `lv_obj_set_style_*`，
而 LVGL 的 set_style 是**无条件 invalidate** 的 —— 于是每秒的脏区里白白
多出一整条周条（约 130×34px）。加了一个 `(今天|目标日|圆点位图)` 的 key，
不变就整段跳过。

**实测对比（同一块板子，间隔一轮刷机）**

| 指标 | 改动前 | 改动后 |
|---|---|---|
| 每帧渲染耗时 | **107 ms** | **6 ms** |
| 平均主频 | 162 MHz | **128 MHz** |
| 80 MHz 档占比 | 47 % | **70 %** |
| 核 1 空闲 | 87 % | **98 %** |
| 绘制缓冲 | 2×240KB PSRAM | 2×32KB 内部 RAM |

PM 分项（改后）：`APB_MIN 58% + APB_MAX 12% = 70% 在 80MHz`，`CPU_MAX 28%`；
锁表里 `lvgl` 从 21% 掉到 **3%**，剩下的是 `rtos0 17%`（核 0 的 WiFi）
和 `rtos1 14%`。

**还剩的 28% 在 240MHz 怎么来的**：几乎全是核 0 的 WiFi 任务
（DTIM=1，每 102ms 醒一次处理 beacon）。要再往下压就得动 WiFi 省电档
（`WIFI_PS_MAX_MODEM` / `listen_interval`），代价是网页和 MQTT 响应变慢 ——
这是产品取舍，不是技术障碍。
### 9.19 WiFi 省电档调优（实测，收益有限）

改了两处：

```c
wc.sta.listen_interval = 3;                       /* 默认 1：每 100ms 醒一次 */
esp_wifi_set_ps(WIFI_PS_MAX_MODEM);               /* 原来 MIN_MODEM */
```

真机对比（P1-1 局部渲染之后，同一块板子）：

| 配置 | 核 0 占用 | 网页请求时延 | 平均主频 | 240M 档占比 |
|---|---|---|---|---|
| MIN_MODEM + li=3（原） | 5 % | 40–100 ms | 128 MHz | 30 % |
| MAX_MODEM + li=5 | 2–3 % | 39–**562** ms | 126 MHz | 29 % |
| **MAX_MODEM + li=3（选定）** | 2–4 % | 100–256 ms | 126 MHz | 28 % |

**结论：核 0 的 CPU 占用从 5% 降到 3%，但整体档位占比几乎没动。**
原因是 240 MHz 的时间由**两个核的并集**决定（`rtos0 17% ∪ rtos1 14% ≈ 28%`），
单靠 WiFi 省电挤不动它 —— 想让平均主频继续下降，要么继续砍核 1（渲染已经只剩
6ms，没什么可砍），要么上 P2（深睡）或者干脆固定 80 MHz。

顺带记一个反直觉的点：`listen_interval=5` 时网页偶尔要 562 ms 才回来，
因为下行数据最多要等 5 个 beacon（500 ms）才被收下。li=3 是时延和功耗的折中点。
### 9.20 为什么是 70% / 28% —— 用排除法测出来的

现象：任务管理器显示两个核都只有 1~5% 占用，但 PM 统计里 **28~31% 的时间
在 240 MHz**。看起来矛盾，于是做了三组对照实验：

| 实验 | 改动 | 240M 占比 |
|---|---|---|
| 基线 | tick 2ms、MIN_MODEM、网页 1Hz 轮询 | 28–31 % |
| A | LVGL 心跳 2ms → 10ms（定时器中断 500→100 次/秒） | 30–31 %（无改善） |
| B | 静默 60 秒，完全不发 HTTP 请求 | **26 %**（几乎无变化） |

A、B 都排除了，说明既不是 LVGL 心跳，也不是网页轮询。

**真正的来源：`rtos0/rtos1` 这两把锁的持有时间。**

```
wifi    APB_FREQ_MAX  … 16 %
rtos0   CPU_FREQ_MAX  … 15 %     ← 核 0 "不在 idle 循环里"的时间
rtos1   CPU_FREQ_MAX  … 13 %     ← 核 1 同上
lvgl    CPU_FREQ_MAX  … 2  %
```

`rtos0 ∪ rtos1 ≈ 26%`，正好等于 CPU_MAX 的占比。

关键在于：**FreeRTOS 的运行时间统计只算"任务在跑"的时间**，而 `rtos` 锁覆盖的是
"这个核从离开 idle 到重新进入 idle"的全部时间，包含：

1. 中断进入/退出（`esp_pm_impl_isr_hook()` → `leave_idle()` 立刻拿锁）；
2. 被唤醒任务的调度与执行；
3. **频率切换本身的耗时** —— 240↔80 要改 PLL 分频、调 MSPI 时序，
   一次约 100–200 µs（`rtc_clk_cpu_freq_to_pll_mhz()` 里还有两处 40µs 等待）。

所以真实图景是：**每被唤醒一次，就要付一次"升频 + 跑活 + 降频"的成本**。
WiFi beacon（每 100ms）、esp_timer、我们 1Hz 的任务都在持续唤醒核，
每次几百微秒的切换开销累积起来就是 26%。

**结论**：这 26% 不是"某个任务在吃 CPU"，而是 DFS 这种"按需升降频"机制在
频繁唤醒下的固有开销。软件侧已没有什么可砍的（渲染 6ms、BLE 关、页面轮询无影响）。

要真正消掉它，只有一条路：**固定 80 MHz，不做 DFS** —— 没有升频就没有切换开销，
240MHz 占比直接变 0。代价是渲染 6ms → 约 18ms（相对 1 秒周期仍然可以忽略）。
### 9.21 手动拉高主频实验（网页按钮 / `GET /api/pmtest`）

为了直观验证"DFS 是按锁而不是按负载调频"，加了一个测试接口：

```
GET /api/pmtest?ms=10000&core=1&busy=1   # 持 CPU_MAX 锁 + 满载跑 10 秒
GET /api/pmtest?ms=10000&core=1&busy=0   # 只持锁、不干活，10 秒
```

（默认 10 秒，够 1 Hz 采样画出 10 个点；上限 30 秒。）

网页「任务管理器 → CPU」页底部有两个按钮对应这两条。

**真机结果（1 Hz 采样，看"现在主频"这一列）**

| 阶段 | 核 1 占用 | 现在主频 | 240M 档位占比 |
|---|---|---|---|
| 基线 | 1–2 % | 119–124 MHz | 29 % |
| 满载 3 秒（busy=1） | 2 → **92 → 100 → 100** → 12 % | 120 → **230 → 240 → 240** → 133 MHz | 29 → **34 %** |
| 只持锁 3 秒（busy=0） | 1 → 4 → 2 → 2 → 3 %（**几乎没干活**） | 118 → 148 → **240** → 212 → 123 MHz | 34 → **38 %** |

**这就是最直接的证据**：

- `busy=1`：CPU 占用和主频一起上去 —— 符合直觉；
- `busy=0`：**一点活都没干，主频照样到 240 MHz** —— 因为 `esp_pm` 只看"有没有
  `CPU_FREQ_MAX` 锁"，不看"CPU 忙不忙"。

反过来也成立：一个满负荷但不持锁的任务，频率不会升。这正是 §9.15 里
"任务里永远读到 240"的同一套机制 —— 那次是中断替我们持了锁。

> 结论：想让某段代码跑满速，必须自己 `esp_pm_lock_acquire(ESP_PM_CPU_FREQ_MAX)`；
> 反过来，想省电就要检查"谁在持锁"，而不是"谁在忙"。

**10 秒版实测（busy=0，只持锁不干活）**

```
触发: {ok:true, ms:10000, core:1, busy:false}

 0: 核0  6% 核1  3% | 现在 126 MHz | 平均 130 MHz | 240M 31%
 1: 核0  6% 核1  5% | 现在 240 MHz | 平均 134 MHz | 240M 33%   ← 锁一拿，立刻 240
 ...
 8: 核0  7% 核1  4% | 现在 240 MHz | 平均 153 MHz | 240M 45%
 9: 核0  4% 核1  4% | 现在 238 MHz | 平均 157 MHz | 240M 48%
10: 核0  8% 核1  4% | 现在 128 MHz | 平均 156 MHz | 240M 47%   ← 锁一放，立刻回来
```

整整 9 秒里 CPU 占用一直在 2~11%，主频却死守 240 —— **"按锁调频"这件事被拍得清清楚楚**。
### 9.22 低功耗空闲态的尝试：为什么"空闲时降到 80MHz"用 DFS 做不到

**用户的设计**：首轮取数（天气/电费/时间）完成后，取数任务睡眠，主频降到 80MHz，
只保留读秒和网页服务；按键 / 定时器 / 全屏刷新时才把主频提上去。

**照这个设计做了三件事**

1. 加了"活动窗口"（`pm_ctl_activity_ping(ms)` / `pm_ctl_is_active()`）：
   LVGL 只在窗口内持 `CPU_FREQ_MAX`，其余时间不持锁，指望读秒那一帧跑在 80MHz；
2. 把 `stkmon` 任务与 `pwr_sample` 定时器并进 `sensors` 的 1Hz 心跳（少两个唤醒源）；
3. 天气任务的轮询从 1 秒一次改成"空闲时 5 秒一次"。

**实测：240MHz 占比纹丝不动，还是 28~29%。**

```
改前： 平均 126 MHz | 80M 70% | 240M 29%
改后： 平均 126 MHz | 80M 70% | 240M 28%
```

**为什么？** 因为卡住频率的不是我们的锁，也不是那些周期任务，而是**内核自己**。
电源管理文档里那句话：

> RTOS 可以要求 CPU 在有任务准备开始运行时以最高配置频率工作。

`esp_pm` 给每个核挂了一把 `rtos0/rtos1` 的 `CPU_FREQ_MAX` 锁：**只要这个核上有
任务就绪，内核就持锁**，而 APB_MIN（80MHz）只在**两个核都进 idle** 时才生效。

于是：

- "读秒重绘"这件事本身就要跑一个任务（LVGL 任务）→ 内核持锁 → **必然是 240MHz**；
- 不持我们自己的锁也没用，`rtos` 锁已经替我们把频率顶上去了（实测我们那把锁只值 4MHz，见 §9.17）。

**结论：在 ESP-IDF 的 DFS 框架下，"任务在跑但主频是 80"这件事不存在。**
想要"空闲 80MHz + 按需提升"，只有两条路：

| 方案 | 效果 | 代价 |
|---|---|---|
| **A. 固定 80MHz（关掉 DFS）** | 240MHz 占比直接 0，平均 80MHz，省 8~10 mA | 渲染 6→18ms；TLS 拉数据慢 1.5~2 倍；**没有"提升"能力** |
| B. 保持 DFS（现状） | 空闲 80、一有任务就 240，实际 70/30 | 就是现在这样 |
| C. Light-sleep | 平均电流降到 1~3mA | 网页/BLE 只能在唤醒窗口用，产品形态变了 |

**所以用户的思路要落地，正确形态是 A**：固定 80MHz 本身就是"空闲态"，
而"提升到 240"在这个框架里做不到——除非把 DFS 整个关掉再谈别的。

顺带：既然活动窗口对频率没有影响，它现在只起两个小作用——把 PM 锁的
acquire/release 次数减半、给以后可能上 light-sleep 留个判据。要不要留可以再定。

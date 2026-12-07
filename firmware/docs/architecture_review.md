# 架构审视：对照 Performance Monitor 与 Power Management

> 参照乐鑫文档：
> - [性能监视器（ESP32-S3）](https://docs.espressif.com/projects/esp-idf/zh_CN/latest/esp32s3/api-reference/system/perfmon.html)
> - [电源管理（ESP32-S3）](https://docs.espressif.com/projects/esp-idf/zh_CN/latest/esp32s3/api-reference/system/power_management.html)
> - 用户给的 v4.2.1 perfmon 页（ESP32）用到的正是同一套 `xtensa_perfmon_*` API。
>
> 结论先放前面：**perfmon 不是我们需要的常驻工具，但可以拿来做一次性标定；
> 真正该做的是"减少周期唤醒源 + 减少持锁者"，本轮已经开始。**

---

## 1. Performance Monitor：能用，但用错了地方

### 它是什么

S3 上有 `perfmon` 组件（注意：组件名是 `perfmon`，不是老文档里的 `esp_perfmon`；
`CMakeLists.txt` 里只对 xtensa 架构编译，S3 的 LX7 在内）。API 很底层：

```c
xtensa_perfmon_init(id, select, mask, kernelcnt, tracelevel);  // PMCTRLx
xtensa_perfmon_start();                                        // PGM=1
uint32_t v = xtensa_perfmon_value(id);                         // PMx
xtensa_perfmon_stop();
```

只有 **2 个计数器**，`select/mask` 从 `xtensa_perfmon_masks.h` 里挑事件
（cycles / instructions / load-store / branch / interrupt 等），还能用
`tracelevel` 只统计"中断级 > N"的时段。

### 为什么不适合我们

| 需求 | perfmon | 我们现在的做法 |
|---|---|---|
| 持续看"谁在占 CPU" | 只有 2 个计数器，要手动 start/stop，不能同时盯 N 个任务 | FreeRTOS 运行时间统计（每任务 runtime），1 Hz 采样 |
| 看"哪把 PM 锁在阻止降频" | 完全不涉及 | `esp_pm_dump_locks` + 解析 |
| 看"这段时间 CPU 跑在多少 MHz" | 不涉及 | PM 模式时间戳差分 |

所以 **perfmon 不适合替换现有的任务管理器**。

### 但它有一个我们确实缺的能力

我们现在报的"每帧渲染 7 ms"是 **墙钟时间**。同样一段代码：

- 在 240 MHz 下 7 ms；
- 在 80 MHz 下可能 21 ms。

**墙钟混进了频率变化的影响，不是"工作量"。** perfmon 数的是 **cycle 数**，
不受 DFS 影响，这才是"这段代码到底多贵"的客观指标。

建议（还没做）：加一个一次性的标定开关，用 `xtensa_perfmon_*` 数一遍
`lv_timer_handler()` 的 cycle，把"渲染工作量"从"渲染墙钟"里分离出来。
实现要点：`init(id, PERFMON_EV_CYCLES, ...)` → 渲染前 `start` → 渲染后 `value`。

---

## 2. Power Management：文档印证了我们踩过的每个坑

### 2.1 S3 的调频表（文档原文，max=240）

| 持有哪些锁 | CPU | APB |
|---|---|---|
| `ESP_PM_CPU_FREQ_MAX` | 240 MHz | 80 MHz |
| 只持 `ESP_PM_APB_FREQ_MAX` | **80 MHz** | 80 MHz |
| 无锁 | `esp_pm_configure()` 的 min（我们配的 80） | 同左 |

文档还有一句关键的话：

> RTOS 可以要求 CPU 在有任务准备开始运行时以最高配置频率工作。

**这就是 `rtos0` / `rtos1` 的来历** —— 它不是"某个任务在持锁"，而是**内核自己**：
只要某个核离开 idle，它就替我们持有 `CPU_FREQ_MAX`。这也是我们前几轮
"在任务里读主频永远是 240"和"只持锁不干活主频也到 240"两个现象的根源。

### 2.2 各驱动的持锁行为（文档表格，和我们的实测对得上）

| 驱动 | 持锁 | 我们的观察 |
|---|---|---|
| WiFi | `esp_wifi_start()` → `stop()` 期间持 `APB_FREQ_MAX`；**开了 modem sleep 且广播关闭时释放** | `wifi` 锁 16–25%（APB 锁，只影响 APB，不会把 CPU 顶到 240） |
| Bluetooth | `esp_bt_controller_enable()` → `disable()` 期间持 `APB_FREQ_MAX`（+ `NO_LIGHT_SLEEP`） | 我们关掉 BLE 后 CPU 才降得下来 —— 说明实现里实际还挂了 `CPU_FREQ_MAX`（`btdm_lp.c` 里就是 `ESP_PM_CPU_FREQ_MAX`），**文档与代码在此处不一致，以代码为准** |
| SPI master / I2C / I2S | 传输期间持 `APB_FREQ_MAX` | `spi_master` 锁 2–3% |

### 2.3 文档里我们还没用上的两个 API

```c
esp_pm_get_lock_stats_all(stats[ESP_PM_LOCK_MAX]);   // 每类锁：创建数 / 获取次数
esp_pm_lock_get_stats(handle, &inst);                // 单把锁：含 time_held（需 PM_PROFILING）
```

后者带 **`time_held`（累计持有微秒）** —— 比我们现在的"dump 成文本再 sscanf"干净得多。
但目前只能用于**我们自己创建的锁**（`lvgl`、`stress`），`rtos0/rtos1/wifi/spi_master`
的 handle 不归我们管，只能走 `esp_pm_dump_locks()`。所以：

- 自己的锁 → 用结构化 API（待改）；
- 别人的锁 + 模式时间 → 继续用 dump（已加 500 ms 缓存，避免 1 秒两次）。

### 2.4 文档给的三条省电建议 vs 我们的状态

| 文档建议 | 我们的状态 |
|---|---|
| "将组件使用的电源管理锁降到最少" | 已关 BLE（它持 CPU 锁）；LVGL 只在渲染期间持锁 |
| `esp_timer` 用 `skip_unhandled_events` 减少唤醒 | **没做** —— 我们的 1 Hz 采样、2 ms LVGL tick 都可以考虑 |
| 外设时钟源选 REF_TICK / XTAL，免受 APB 变化影响 | 没做（SPI/I2C 都跟 APB，DFS 下要小心；目前实测没出问题） |

---

## 3. 调度简洁性审视：8 个周期唤醒源 → 6 个

### 审视前的清单

| 唤醒源 | 周期 | 醒来干什么 |
|---|---|---|
| `lvgl` 任务 | 2–40 ms | 渲染 + 跑 LVGL 定时器 |
| LVGL 心跳 `esp_timer` | **2 ms（500 次/秒）** | `lv_tick_inc(2)` |
| `sensors` 任务 | 1 s | SHT30 每 10 s / 电池每 30 s —— **每秒空醒 10 次** |
| `net_ops` 任务 | 1 s | 轮询 WiFi/MQTT 状态 |
| `elec` 任务 | 500 ms | MQTT socket 轮询 |
| `weather` 任务 | 1 s | 轮询"该刷新了吗" |
| `stkmon` 任务 | 5 s | 只为打一行栈水位日志 |
| `pwr_sample` 定时器 | 1 s | 采样 + PM dump 解析 |

**8 个独立唤醒源，其中 5 个是 1 Hz 级轮询。** 每次唤醒在 DFS 下都要付
"升频 + 调度 + 降频"≈200–400 µs 的成本 —— 这就是 §9.20 里那 26% 的来源。

### 本轮已做（低成本、零风险）

1. **删掉 `stkmon` 任务**，把"栈水位 + 主频探针 + 每 20 秒 PM dump"并进
   `sensors` 的 1 Hz 心跳（每 5 拍执行一次）；
2. **删掉 `pwr_sample` 定时器**，功耗采样改由同一个心跳驱动（`power_model_tick()`）；
3. LVGL 心跳试过 2 ms → 10 ms（`500 → 100 次/秒`）：实测 240 MHz 占比没有改善
   （28% → 30%），已回退，**但这条仍然建议做**——它减少的是中断次数，
   对"调度简洁"有利，只是不体现在频率占比上。

实测（改后）：

```
任务列表：stkmon 消失（任务数 3 → 2）
日志：仍是每 5 秒一行"栈余量 + 主频探针"，第 4 拍多打一次 PM dump
渲染 7.6 ms/帧 | 平均 125–126 MHz | 80M 70% / 240M 28%
```

240 MHz 占比**没有明显下降** —— 说明剩下的 28% 不是这些 1 Hz 轮询造成的
（和 §9.20 的结论一致：是中断/调度/切频开销本身）。

### 还剩哪些"可以更简洁"的地方（按性价比排序）

| # | 改动 | 收益 | 风险 |
|---|---|---|---|
| 1 | `weather` 任务 1 Hz 轮询 → 由心跳按"下次刷新时刻"触发 | 减少 1 个唤醒源 | 低 |
| 2 | `net_ops` 1 Hz 轮询 → `xEventGroupWaitBits(..., portMAX_DELAY)` 事件驱动 | 减少 1 个唤醒源 | 中（要理顺 WiFi 事件与重连状态机） |
| 3 | `elec` 500 ms 轮询 → MQTT `poll(timeout)`，只在 keepalive 到期时醒 | 减少 1 个唤醒源，500 ms → 数秒 | 中（keepalive 逻辑要重写） |
| 4 | `sensors` 1 Hz → 由心跳统一调度，不同周期用"下次到期时刻"而非取模 | 空转更少 | 低 |
| 5 | 测量代码 Kconfig 可关（`APP_POWER_MONITOR`） | 生产固件里 1 Hz 采样 + dump 全消失 | 低 |
| 6 | perfmon 标定渲染 cycle（一次性） | 得到不受 DFS 影响的"工作量" | 低 |

---

## 4. 一句话总结

- **perfmon**：S3 能用（组件名 `perfmon`），但只有 2 个计数器，适合**一次性标定**，
  不适合替换任务管理器。值得加一个"用 cycle 数代替墙钟"的渲染标定。
- **电源管理**：文档把我们的三个现象全解释了 —— 调频按锁、RTOS 自己持锁、
  WiFi/BT 常驻持锁。我们已经按这个模型把 BLE 关掉、把 LVGL 锁收窄到渲染期间。
- **调度简洁**：本轮把 8 个周期唤醒源降到 6 个（合并 `stkmon` 与 `pwr_sample`），
  剩下的 1 Hz 轮询建议继续事件化。但要说清楚：**这些改动省的是"唤醒次数"，
  不是那 26% 的 240 MHz 时间** —— 后者只能靠"固定 80 MHz"或"上 light sleep"解决。

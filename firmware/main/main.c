/**
 * @file main.c
 * @brief 应用入口 —— 只负责「按依赖顺序初始化 + 创建任务」，业务逻辑都在组件里。
 *
 * 启动顺序（每一步都有真实依赖，不能随意调整）：
 *   1. NVS / app_state       —— 后面所有模块都要写状态
 *   2. 配置载入               —— WiFi / 天气凭据
 *   3. SD 卡 / 日程存储       —— 必须在 UI 之前，否则首帧查不到日程
 *   4. RLCD + LVGL           —— 尽早点亮屏幕，用户能立刻看到反馈
 *   5. 首屏 UI               —— 骨架先画出来，天气等数据到了再填
 *   6. I2C → RTC/SHTC3/电池  —— 板载传感器
 *   7. Wi-Fi（建 netif，起 lwIP tcpip 线程）
 *   8. SNTP → 天气首次拉取    —— 必须在网络栈之后；SNTP 依赖 tcpip 线程
 *   9. 按键 + 后台任务       —— 传感器轮询、天气定时刷新
 *
 * 调试提示：
 *   · 每个阶段都有形如 "[n/9] ..." 的日志，最后成功的编号能缩小到模块。
 *   · 阶段之间会跑一次堆完整性检查（见 heap_check）。
 *   · 启动后 5 秒打印一次各任务栈余量（见 housekeeping_report，挂在 sensors 心跳上）。
 *     ⚠ 这是排查栈溢出最直接的手段：栈不足会踩坏返回地址，崩溃现象
 *       会出现在完全无关的位置（FreeRTOS 内部、PC 变成野地址），
 *       只看崩溃栈是查不出来的。
 */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "app_state.h"
#include "boot_trace.h"
#include "pm_ctl.h"
#include "power_model.h"
#include "quota_client.h"
#include "power_source.h"
#include "bsp_audio.h"
#include "bsp_lvgl.h"
#include "bsp_battery.h"
#include "bsp_button.h"
#include "bsp_display.h"
#include "bsp_i2c.h"
#include "bsp_rtc.h"
#include "bsp_sdcard.h"
#include "bsp_shtc3.h"
#include "electricity.h"
#include "esp_chip_info.h"
#include "esp_core_dump.h"
#include "esp_err.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "host_audio.h"
#include "host_udp.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "json_mem.h"
#include "log_capture.h"
#include "lvgl.h"
#include "net_config.h"
#include "net_services.h"
#include "proactive_alert.h"
#include "scheduler.h"
#include "sd_log.h"
#include "ui.h"
#include "ui_boot_progress.h"
#include "ui_fonts.h"
#include "utodo_client.h"
#include "voice_engine.h"
#include "weather_client.h"
#include "web_server.h"

static const char *TAG = "app";

/* ==========================================================================
 * 内存完整性检查
 *
 * 在初始化每个阶段之间调用。堆被踩坏时会在"那一次分配/释放"上直接断言，
 * 从而把问题钉在某个阶段里 —— 比事后看到一句无意义的 LoadProhibited 有用得多。
 * ========================================================================== */
static bool heap_check(const char *stage)
{
    if (!heap_caps_check_integrity_all(true)) {
        ESP_LOGE(TAG, "!!! 堆完整性检查失败，发生于阶段: %s", stage);
        return false;
    }
    ESP_LOGI(TAG, "    堆校验 OK (%s): 内部空闲 %u B / 最小 %u B",
             stage,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    return true;
}

/* ==========================================================================
 * 任务句柄记录（供栈水位监控使用）
 * ========================================================================== */
#define TASK_MAX_TRACKED 8

typedef struct {
    const char     *name;
    TaskHandle_t    handle;
    uint32_t        stack_words;   /* 创建时申请的栈大小（字节） */
} tracked_task_t;

static tracked_task_t s_tasks[TASK_MAX_TRACKED];
static size_t s_task_count = 0;

/**
 * @brief 创建任务并记录句柄，便于之后查栈水位。
 *
 * ★ 栈优先放 PSRAM（`xTaskCreatePinnedToCoreWithCaps`）。
 *
 * 内部 RAM 在 Wi-Fi + BLE 起来之后只剩 10KB 量级，而 net_ops 要 16KB 栈：
 * 实测就是这样创建失败的——
 *     E app: 创建任务 net_ops 失败
 *     I app: 堆校验 OK (tasks): 内部空闲 11423 B
 * 任务没起来的后果非常隐蔽：天气、校时、定时刷新整条链路都不存在，
 * 但界面只显示"等待天气数据"，日志里也没有任何 weather 相关输出
 * （连错误都没有），排查时很容易怀疑网络或 TLS。
 *
 * PSRAM 有 7.9MB 闲置，栈放那里完全够；PSRAM 不可用时自动退回内部 RAM。
 * 需要 CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=y（本工程已开）。
 */
static bool create_task_tracked(TaskFunction_t fn, const char *name, uint32_t stack_bytes,
                                void *arg, UBaseType_t prio, BaseType_t core)
{
    TaskHandle_t h = NULL;
    BaseType_t rc = xTaskCreatePinnedToCoreWithCaps(fn, name, stack_bytes, arg, prio, &h, core,
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    const char *where = "PSRAM";
    if (rc != pdPASS) {
        /* 没有 PSRAM 时（或栈小到不必外置）退回内部 RAM */
        where = "内部RAM";
        rc = xTaskCreatePinnedToCore(fn, name, stack_bytes, arg, prio, &h, core);
    }
    if (rc != pdPASS) {
        ESP_LOGE(TAG, "创建任务 %s 失败（%u 字节栈，PSRAM 与内部 RAM 都不够）",
                 name, (unsigned)stack_bytes);
        return false;
    }
    ESP_LOGI(TAG, "       任务 %-8s 栈 %5u B @%s", name, (unsigned)stack_bytes, where);
    /* 登记栈总量（字节），供网页"任务管理器"算使用率。
     * 注意 ESP-IDF 的 usStackHighWaterMark 也是**字节**，不是 vanilla FreeRTOS 的字。 */
    power_model_note_stack(name, stack_bytes);

    if (s_task_count < TASK_MAX_TRACKED) {
        s_tasks[s_task_count].name = name;
        s_tasks[s_task_count].handle = h;
        s_tasks[s_task_count].stack_words = stack_bytes;
        s_task_count++;
    }
    return true;
}

/* ==========================================================================
 * 按键事件：只改状态，真正的界面更新由 UI 任务统一做
 * ========================================================================== */
static void on_button(bsp_btn_id_t id, bsp_btn_event_t evt, void *user)
{
    (void)user;
    (void)id;
    (void)evt;

    /* 交互要跟手 + 顺手把 Wi-Fi 窗口打开。
     * 电池模式下射频默认是关的，用户按键通常就是想看网页/刷新数据。 */
    pm_ctl_activity_ping(3000);
    net_duty_wake(300);

    if (id == BSP_BTN_KEY) {
        switch (evt) {
        case BSP_BTN_EVT_CLICK:
            /* 播报期间短按 KEY 直接打断播报；云推送弹窗期间短按关闭；待办视图下翻页；其余切明日课表 */
            if (host_audio_trigger_barge_in()) {
                break;
            }
            if (utodo_client_get_alert(NULL, 0, NULL, 0, NULL)) {
                utodo_client_dismiss_alert();
                break;
            }
            if (ui_schedule_get_mode() == 1) {
                ui_schedule_scroll(+1);
            } else {
                app_state_sched_day_step(+1);
            }
            break;
        case BSP_BTN_EVT_DOUBLE_CLICK:
            /* 列表往下翻一页（日程或待办均适用） */
            ui_schedule_scroll(+1);
            break;
        case BSP_BTN_EVT_LONG_PRESS:
            /* 刷新天气 + 云端待办 + 全屏重绘 */
            ui_request_weather_refresh();
            utodo_client_request_refresh();
            bsp_lvgl_invalidate_all();
            break;
        default:
            break;
        }
    } else if (id == BSP_BTN_BOOT) {
        switch (evt) {
        case BSP_BTN_EVT_CLICK:
            /* 待办视图上翻页；其余周条左移一天 */
            if (ui_schedule_get_mode() == 1) {
                ui_schedule_scroll(-1);
            } else {
                app_state_sched_day_step(-1);
            }
            break;
        case BSP_BTN_EVT_DOUBLE_CLICK:
            ui_schedule_scroll(-1);
            break;
        case BSP_BTN_EVT_LONG_PRESS:
            /* 右栏三态切换：日程 → 云端待办 → 整月日历 → 日程 */
            ui_schedule_calendar_toggle();
            break;
        default:
            break;
        }
    }
}

/* ==========================================================================
 * 传感器轮询任务（核 0）
 * ========================================================================== */
/**
 * @brief LVGL 空闲钳制的判据：活动窗口内 或 秒显示开着 → 都要短钳制。
 *
 * 秒显示开着时必须保持 ~1Hz 刷新精度，否则每 400ms 才醒一次，
 * 秒针会变成 0.8 次/秒、肉眼可见地卡。
 */
static bool app_is_active_probe(void)
{
    return pm_ctl_is_active() || ui_seconds_enabled();
}

static void housekeeping_report(void);   /* 定义在后面（sensors 心跳里每 5 拍调一次） */

/**
 * @brief 排障用：挂起/恢复所有应用任务，只留心跳与网络栈。
 *
 * 目的：判断 light-sleep 不生效是不是"任务唤醒太频繁"造成的。
 */
void app_halt_tasks(bool halt)
{
    static bool halted = false;
    if (halted == halt) {
        return;
    }
    for (size_t i = 0; i < s_task_count; i++) {
        if (s_tasks[i].handle == NULL) {
            continue;
        }
        if (halt) {
            vTaskSuspend(s_tasks[i].handle);
        } else {
            vTaskResume(s_tasks[i].handle);
        }
    }
    halted = halt;
    ESP_LOGW(TAG, "【排障】应用任务 %s", halt ? "已挂起" : "已恢复");
}

static void sensor_task(void *arg)
{
    (void)arg;

    const TickType_t period = pdMS_TO_TICKS(1000);
    uint32_t tick = 0;
    const uint32_t indoor_period_s = APP_SENSOR_INTERVAL_SEC;
    const uint32_t battery_period_s = APP_BATTERY_INTERVAL_SEC;

    /* 上电立刻采一次，别让界面空着等 10 秒 */
    bool read_indoor = true;
    bool read_battery = true;

    for (;;) {
        if (read_indoor || (tick % indoor_period_s) == 0) {
            float t = 0.0f, h = 0.0f;
            if (bsp_shtc3_read(&t, &h) == ESP_OK) {
                app_state_set_indoor(t, h, true);
                /* 注意：这里刻意不用 %f，避免浮点格式化路径 */
                ESP_LOGD(TAG, "室内温度 %d.%d C, 湿度 %d %%",
                         (int)t, (int)((t < 0 ? -t : t) * 10) % 10, (int)h);
            } else {
                app_state_set_indoor(0.0f, 0.0f, false);
            }
            read_indoor = false;
        }

        if (read_battery || (tick % battery_period_s) == 0) {
            float v = 0.0f;
            uint8_t pct = 0;
            if (bsp_battery_sample(&v, &pct) == ESP_OK) {
                app_state_set_power(v, pct, bsp_battery_is_charging(), true);
            } else {
                app_state_set_power(0.0f, 0, false, false);
            }
            read_battery = false;
        }

        /* ---- 1 Hz 心跳：把"周期小事"都挂在同一个任务上 ------------------
         * 早期它们是各自独立的唤醒源（power_model 的 esp_timer、stkmon 任务），
         * 每次唤醒在 DFS 下都要付一次升频/降频开销。合并后周期唤醒源少两个。 */
        power_model_tick();

        /* Wi-Fi 按需：每秒检查窗口（电池模式下才真正起作用） */
        net_duty_tick();

        /* 手动省电状态无需周期判断，保留心跳调用位置 */
        if ((tick % 2) == 0) {
            power_source_tick();
        }

        if ((tick % 5) == 4) {          /* 每 5 秒：栈水位 + 主频探针 */
            housekeeping_report();
        }

        tick++;
        vTaskDelay(period);
    }
}

/* ==========================================================================
 * 网络运维任务（核 0）：首次天气拉取 + 定期刷新 + 周期校时
 * ========================================================================== */

/** 失败后多久重试（毫秒）。天气接口偶发超时/内存紧张很常见，
 *  干等一个完整周期（默认 30 分钟）会让界面长时间停在"等待天气数据"。 */
#define WEATHER_RETRY_MS   (120u * 1000u)
/** 连续失败时的短重试间隔（前 3 次）。 */
#define WEATHER_FAST_RETRY_MS   (15u * 1000u)
/** SNTP 重新校时间隔：6 小时（用 esp_timer 单调时间，不靠循环次数）。 */
#define SNTP_RESYNC_INTERVAL_US (6LL * 60 * 60 * 1000000LL)

/**
 * @brief 系统时间是否"大致正确"，可以发 TLS 请求。
 *
 * ★ 这里以前要求 `net_time_seconds_since_sync() >= 0`（即 SNTP 必须成功同步过
 *   至少一次），否则一次天气请求都不发。问题是 RTC（PCF85063，带电池）在开机时
 *   就已经把系统时间带起来了，而 TLS 证书校验只要求"时间落在证书有效期内"——
 *   根本不需要 SNTP。于是 NTP 被运营商/路由器挡掉时，会出现：
 *       · 屏幕上时钟、日期完全正常；
 *       · 状态栏却永远停在"等待天气数据"（因为一次请求都没发，连错误都没记）；
 *       · 日志里除了一句"网络不可用"什么都没有。
 *   现在改成看系统时间本身：比 2023-11-14 晚就认为可用。
 */
static bool app_time_is_sane(void)
{
    const time_t now = time(NULL);
    return now > 1700000000;   /* 2023-11-14T22:13:20Z */
}

static void net_task(void *arg)
{
    (void)arg;      /* 配置走 net_config_snapshot()，不再缓存启动时的那一份 */

    app_config_t live_cfg;
    uint32_t interval_ms = 30u * 60u * 1000u;
    if (net_config_snapshot(&live_cfg) == ESP_OK) {
        interval_ms = (uint32_t)live_cfg.weather_interval_min * 60u * 1000u;
    }

    /* 第一行就打出来：串口里如果连这句都没有，说明是任务没跑起来，
       而不是在等网络/等时间 —— 这两种情况的排查方向完全不同。 */
    ESP_LOGI(TAG, "天气任务已启动（门限：联网 + 系统时间可用；周期 %u 分钟）",
             (unsigned)(interval_ms / 60000u));

    /* 等联网 + 时间可用，最多等 90 秒 */
    for (int i = 0; i < 90; i++) {
        if (net_is_connected() && app_time_is_sane()) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    if (!net_is_connected()) {
        ESP_LOGW(TAG, "网络不可用，天气功能待联网后自动重试");
    } else if (!app_time_is_sane()) {
        ESP_LOGW(TAG, "系统时间无效（RTC 未走时且 SNTP 未同步），天气暂不拉取");
    }

    uint32_t since_try_ms = 0;
    uint32_t wait_ms = 0;            /* 0 = 立刻拉第一次 */
    bool interval_is_regular = true; /* false = 当前 wait_ms 是失败重试间隔 */
    bool need_fetch = true;
    int fetch_fails = 0;             /* 连续失败计数：决定用短重试还是常规间隔 */
    int not_ready_logs = 0;
    int64_t next_resync_us = esp_timer_get_time() + SNTP_RESYNC_INTERVAL_US;

    for (;;) {
        const int64_t now_us = esp_timer_get_time();

        /* ★ 周期从配置快照实时读取：网页改了 weather_interval_min 后，
         *   不需要重启 net_task 或设备。只有当前用的是常规间隔时才改 wait_ms，
         *   失败重试不受影响。 */
        app_config_t new_cfg;
        if (net_config_snapshot(&new_cfg) == ESP_OK) {
            const uint32_t new_interval =
                (uint32_t)new_cfg.weather_interval_min * 60u * 1000u;
            if (new_interval != interval_ms) {
                ESP_LOGI(TAG, "天气刷新周期更新为 %u 分钟",
                         (unsigned)(new_interval / 60000u));
                interval_ms = new_interval;
                if (interval_is_regular) {
                    wait_ms = interval_ms;
                    if (since_try_ms >= wait_ms) {
                        need_fetch = true;
                    }
                }
            }
        }

        /* ★ 只有真正收到 SNTP 同步回调才会置位；在普通任务上下文回写 RTC。 */
        if (net_time_take_rtc_sync_request()) {
            const esp_err_t rerr = bsp_rtc_sync_from_system();
            if (rerr != ESP_OK) {
                ESP_LOGW(TAG, "SNTP 已同步，但回写 RTC 失败: %s", esp_err_to_name(rerr));
            }
        }

        const bool net_ok = net_is_connected();
        const bool time_ok = app_time_is_sane();
        const bool manual = ui_take_weather_refresh_request();
        if (time_ok) {
            proactive_alert_tick();
        }
        if (net_ok && time_ok) {
            quota_client_tick();
            utodo_client_tick();
        }

        if (!net_ok || !time_ok) {
            /* 每 10 秒说一次为什么不动，避免"界面卡住但日志沉默" */
            if ((not_ready_logs++ % 10) == 0) {
                ESP_LOGW(TAG, "天气暂不拉取：网络=%s 时间=%s（已等 %d 秒）",
                         net_ok ? "已连接" : "未连接",
                         time_ok ? "有效" : "无效",
                         not_ready_logs);
            }
            if (manual) {
                /* ★ 不要把这个请求吃掉：重新挂回去，等网络/时间就绪后立刻执行。
                   否则"网页点了刷新"会静默丢失，用户以为指令没生效。 */
                ui_request_weather_refresh();
                ESP_LOGI(TAG, "收到手动刷新请求，但还没准备好（网络/时间），已重新排队");
            }
        } else {
            not_ready_logs = 0;
            if (manual || (need_fetch && since_try_ms >= wait_ms)) {
                const weather_err_t rc = weather_client_refresh();
                need_fetch = false;
                since_try_ms = 0;
                if (rc == WEATHER_OK) {
                    wait_ms = interval_ms;
                    interval_is_regular = true;
                    fetch_fails = 0;
                } else {
                    /* 前 3 次失败用 15 秒的短间隔：传输层偶发失败（连接被复用坏了、
                     * 服务端抽风）重新连一次通常就好了，没必要让用户等 2 分钟。
                     * 连续失败 3 次才认为"真的不通"，退回常规重试间隔。 */
                    fetch_fails++;
                    wait_ms = (fetch_fails < 3) ? WEATHER_FAST_RETRY_MS : WEATHER_RETRY_MS;
                    interval_is_regular = false;
                    ESP_LOGW(TAG, "天气拉取失败 (rc=%d，连续 %d 次)，%u 秒后重试", (int)rc,
                             fetch_fails, (unsigned)(wait_ms / 1000u));
                }
            }
        }

        /* 每 6 小时重新校时一次：用 esp_timer 单调时间计算真实时长。
         * 断网期间到期不会推进 next_resync_us；恢复连接后立即补一次。 */
        if (net_ok && now_us >= next_resync_us) {
            next_resync_us = now_us + SNTP_RESYNC_INTERVAL_US;
            ESP_LOGI(TAG, "SNTP 6 小时定期重校时");
            net_time_start(NULL, NULL, NULL);
        }

        /* 睡眠长度：就绪且没到点时一次睡 5 秒（唤醒源从 1 次/秒降到 1 次/5 秒），
         * 没就绪（等联网/等时间）或快到点时用 1 秒，保证手动刷新响应不被拖太久。 */
        const uint32_t remain_ms = (since_try_ms >= wait_ms) ? 0 : (wait_ms - since_try_ms);
        uint32_t sleep_ms = 1000;
        if (net_ok && time_ok && remain_ms > 5000) {
            sleep_ms = 5000;
        }
        vTaskDelay(pdMS_TO_TICKS(sleep_ms));
        since_try_ms += sleep_ms;

        /* ★ 到点了就重新标记"该拉了"。
         *
         * 2026-10 修：上一版把 need_fetch 置 false 之后**再也没有置回 true**，
         * 于是：
         *   · 每 30 分钟的定时刷新实际只执行过开机那一次；
         *   · 失败后的 WEATHER_RETRY_MS（2 分钟）重试也从来没触发过。
         * 表现就是"网页里改了 API 地址 → 保存 → 只试一次 → 失败后一整天都是红的"，
         * 看起来像改了配置不生效，其实是根本没有第二次请求。 */
        if (since_try_ms >= wait_ms) {
            need_fetch = true;
        }
    }
}

/* ==========================================================================
 * 栈水位监控（核 0，最低优先级）
 *
 * 用途：栈溢出是 RTOS 上最难查的一类崩溃 —— 它会踩坏返回地址，
 *       最终崩溃点看起来在完全无关的地方（甚至 FreeRTOS 内部）。
 *       有了这个可以直接看出哪个任务栈偏紧。
 *
 * 余量低于警戒线时会打 WARN，低于危险线则直接 abort 并点名 —— 主动失败
 * 远比在后面某个随机位置崩溃好排查。
 * ========================================================================== */
#define STACK_WARN_WORDS   400
#define STACK_PANIC_WORDS  120

/**
 * @brief 周期性的"内务报告"：栈水位 + 主频探针 + 每 20 秒一次的 PM dump。
 *
 * 原来是一个独立的 `stkmon` 任务（5 秒一醒），现在并入 sensors 的 1 Hz 心跳：
 * 减少一个周期唤醒源。危险栈余量仍然直接 abort，行为不变。
 */
static void housekeeping_report(void)
{
    static int round;

    char line[256];
    int pos = 0;
    bool danger = false;
    bool warn = false;

    pos += snprintf(line + pos, sizeof(line) - (size_t)pos, "栈余量(B):");
    for (size_t i = 0; i < s_task_count && pos < (int)sizeof(line) - 40; i++) {
        const uint32_t free_bytes = s_tasks[i].handle
                                        ? uxTaskGetStackHighWaterMark(s_tasks[i].handle)
                                        : 0;
        pos += snprintf(line + pos, sizeof(line) - (size_t)pos, " %s=%u/%u",
                        s_tasks[i].name, (unsigned)free_bytes,
                        (unsigned)s_tasks[i].stack_words);
        if (free_bytes < STACK_PANIC_WORDS) {
            danger = true;
        } else if (free_bytes < STACK_WARN_WORDS) {
            warn = true;
        }
    }

    if (danger) {
        ESP_LOGE(TAG, "%s", line);
        ESP_LOGE(TAG, "有任务栈余量低于 %d，即将触发保护性重启。"
                      "请按上面的数值调大对应任务的栈。", STACK_PANIC_WORDS);
        abort();
    }
    if (warn) {
        ESP_LOGW(TAG, "%s", line);
    } else {
        ESP_LOGI(TAG, "%s", line);
    }

    /* 主频探针 */
    {
        uint32_t rc = 0, ru = 0;
        bsp_lvgl_get_render_stats(&rc, &ru);
        uint32_t ih0 = 0, ih1 = 0;
        pm_ctl_idle_hits(&ih0, &ih1);
        ESP_LOGI(TAG, "主频 %d MHz（上限 %d / 下限 %d），idle 钩子 核0=%u 核1=%u，"
                      "渲染累计 %u 次 %u ms",
                 pm_ctl_cpu_mhz(),
                 CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
                 pm_ctl_min_mhz(),
                 (unsigned)ih0, (unsigned)ih1,
                 (unsigned)rc, (unsigned)(ru / 1000));
    }

    /* 每 20 秒（4 拍）打一次 PM 状态 */
    if ((round % 4) == 3) {
        pm_ctl_dump();
    }
    round++;
}

/* ==========================================================================
 * OTA 回滚健康标记
 *
 * 只有 bootloader 以 PENDING_VERIFY 启动的新固件才需要 mark；普通启动
 * （已 VALID / 没有 otadata）不做任何写操作。必须在关键初始化完成之后调用，
 * 不能在 OTA 上传 handler 里提前 mark。
 * ========================================================================== */
static void ota_mark_healthy(void)
{
    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running == NULL) {
        ESP_LOGW(TAG, "OTA: 找不到当前运行分区，跳过健康标记");
        return;
    }

    esp_ota_img_states_t state = ESP_OTA_IMG_INVALID;
    const esp_err_t qerr = esp_ota_get_state_partition(running, &state);
    if (qerr != ESP_OK) {
        ESP_LOGW(TAG, "OTA: 查询应用状态失败 (%s)，跳过健康标记",
                 esp_err_to_name(qerr));
        return;
    }

    if (state != ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGI(TAG, "OTA: 当前应用状态=%d，不是待验证镜像，无需取消回滚", (int)state);
        return;
    }

    const esp_err_t merr = esp_ota_mark_app_valid_cancel_rollback();
    if (merr == ESP_OK) {
        ESP_LOGW(TAG, "OTA: 关键初始化完成，应用已标记为有效（取消回滚）");
    } else {
        ESP_LOGE(TAG, "OTA: 标记应用有效失败: %s（下次启动仍会尝试回滚）",
                 esp_err_to_name(merr));
    }
}

static const char *reset_reason_name(esp_reset_reason_t reason)
{
    switch (reason) {
    case ESP_RST_POWERON:   return "POWERON";
    case ESP_RST_EXT:       return "EXT";
    case ESP_RST_SW:        return "SW";
    case ESP_RST_PANIC:     return "PANIC";
    case ESP_RST_INT_WDT:   return "INT_WDT";
    case ESP_RST_TASK_WDT:  return "TASK_WDT";
    case ESP_RST_WDT:       return "WDT";
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    case ESP_RST_BROWNOUT:  return "BROWNOUT";
    case ESP_RST_SDIO:      return "SDIO";
    case ESP_RST_USB:       return "USB";
    case ESP_RST_JTAG:      return "JTAG";
    default:                return "OTHER";
    }
}

/* ==========================================================================
 * 入口
 * ========================================================================== */
void app_main(void)
{
    const esp_reset_reason_t rst = esp_reset_reason();
    boot_trace_reset();
    ESP_LOGI(TAG, "");
    ESP_LOGI(TAG, "==================================================");
    ESP_LOGI(TAG, "  ESP32-S3-RLCD-4.2 天气 / 时钟 / 日程助手");
    ESP_LOGI(TAG, "  FreeRTOS + LVGL v%d.%d  |  %s %s",
             LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR, __DATE__, __TIME__);
    /* 这一行专门用来消除"到底烧进去的是哪一版"的歧义：
       抓串口时先看它，和 tools/check_build_stamp.py 的输出对一下即可。
       自检图案 8 会把同一时刻画成屏幕上的方块图案。 */
    ESP_LOGW(TAG, "  BUILD STAMP: %s %s  (自检图案 8 会画出对应版本条)",
             __DATE__, __TIME__);
    ESP_LOGI(TAG, "==================================================");

    /* ★ cJSON 的分配器必须在**第一次 cJSON 使用之前**切到 PSRAM。
     *   默认分配器走内部 RAM：194 条日程约 1500 个节点、约 100KB，导入
     *   （POST /api/sched）或导出（GET /api/sched?all=1）时会把内部堆吃光，
     *   Wi-Fi 的 ppTask 随后分配失败并 ESP_ERROR_CHECK abort。
     *   放在这里（早于状态中枢/网络/网页）保证没有任何模块先于它用 cJSON。 */
    app_json_mem_init();

    bool app_health_ok = true;

    /* ---- 1. 核心状态与显示/LVGL 尽早点亮（BIOS POST 风格启动） -------- */
    (void)log_capture_start(CONFIG_APP_WEB_LOG_BYTES);
    ESP_LOGW(TAG, "上次复位原因: %s (%d)", reset_reason_name(rst), (int)rst);
#if CONFIG_ESP_COREDUMP_ENABLE_TO_FLASH
    if (rst == ESP_RST_PANIC || rst == ESP_RST_INT_WDT ||
        rst == ESP_RST_TASK_WDT || rst == ESP_RST_WDT) {
        esp_core_dump_summary_t *cd = malloc(sizeof(*cd));
        if (cd != NULL) {
            if (esp_core_dump_get_summary(cd) == ESP_OK) {
                ESP_LOGW(TAG, "Flash CoreDump: task=%s pc=0x%08" PRIx32 " cause=0x%" PRIx32 " vaddr=0x%08" PRIx32 " bt0=0x%08" PRIx32 " bt1=0x%08" PRIx32,
                         cd->exc_task,
                         cd->exc_pc,
                         cd->ex_info.exc_cause,
                         cd->ex_info.exc_vaddr,
                         cd->exc_bt_info.depth > 0 ? cd->exc_bt_info.bt[0] : 0U,
                         cd->exc_bt_info.depth > 1 ? cd->exc_bt_info.bt[1] : 0U);
            }
            free(cd);
        }
    }
#endif

    ESP_LOGI(TAG, "[POST] 初始化状态中枢 / 电源模型 / RLCD 显示 / LVGL");
    ESP_ERROR_CHECK(app_state_init());
    (void)power_model_init();
    pm_ctl_activity_ping(5000);
    (void)pm_ctl_start();

    power_model_note_stack("lvgl", BSP_LVGL_TASK_STACK);
    power_model_note_stack("esp_timer", CONFIG_ESP_TIMER_TASK_STACK_SIZE);
    power_model_note_stack("tcpip", CONFIG_LWIP_TCPIP_TASK_STACK_SIZE);
    power_model_note_stack("wifi", 6656);
    power_model_note_stack("sys_evt", CONFIG_ESP_SYSTEM_EVENT_TASK_STACK_SIZE);
    power_model_note_stack("main", CONFIG_ESP_MAIN_TASK_STACK_SIZE);
    power_model_note_stack("ipc0", CONFIG_ESP_IPC_TASK_STACK_SIZE);
    power_model_note_stack("ipc1", CONFIG_ESP_IPC_TASK_STACK_SIZE);

    ESP_ERROR_CHECK(bsp_display_init());

#if CONFIG_RLCD_SELFTEST

#if CONFIG_RLCD_SELFTEST_PATTERN_ONLY
    ESP_LOGW(TAG, "=== 判别实验：只画自检图案，跳过 LVGL 与界面 ===");
    static const char *k_only[9] = {
        "100x100 出墨方块（应为正方形）",
        "边框 + 水平中线（应为规整矩形）",
        "每 15 字节交替 墨/纸",
        "每 8 字节一组交替 墨/纸",
        "白底 + 中央黑方块",
        "刻度尺：8 个等距墨块",
        "单字节标记点",
        "自校准点阵 10x10（应数到 100 个点）",
        "版本戳：全宽横条 + 版本条",
    };
    for (;;) {
        for (int p = 0; p < 9; p++) {
            bsp_display_selftest_pattern(p);
            bsp_display_flush(1000);
            ESP_LOGW(TAG, "  图案 %d : %s", p, k_only[p]);
            vTaskDelay(pdMS_TO_TICKS(CONFIG_RLCD_SELFTEST_DWELL_SEC * 1000));
        }
    }

#else  /* 正常自检：跑有限轮次后继续进主界面 */
    ESP_LOGW(TAG, "=== 裸机显示自检：每张 %d 秒，共 %d 轮 ===",
             CONFIG_RLCD_SELFTEST_DWELL_SEC,
             CONFIG_RLCD_SELFTEST_ROUNDS);
    static const char *k_pat_desc[9] = {
        "左上角 100x100 出墨方块（走映射，应为正方形）",
        "四边框 + 水平中线（走映射，应为规整边框）",
        "每 15 字节交替 墨/纸（不走映射）",
        "每 8 字节一组交替 墨/纸（不走映射）",
        "极性判据：应为白底 + 中央黑方块（黑底白块则极性反了）",
        "字节流刻度尺：每 1875 字节一个墨块，共 8 个",
        "单字节标记：字节 0/50/150/300/1875/3750/7500/14999 处各 1 个",
        "自校准点阵 10x10（数点 + 量点距，判映射）",
        "版本戳：顶部全宽横条 + 23 格版本条（确认烧的是哪一版）",
    };
    for (int round = 0; round < CONFIG_RLCD_SELFTEST_ROUNDS; round++) {
#ifdef CONFIG_RLCD_SELFTEST_ONLY_PATTERN
        const int first = 8;
        const int last = 8;
#else
        const int first = 0;
        const int last = 8;
#endif
        for (int p = first; p <= last; p++) {
            bsp_display_selftest_pattern(p);
            bsp_display_flush(1000);
            ESP_LOGW(TAG, "  图案 %d : %s", p, k_pat_desc[p]);
            vTaskDelay(pdMS_TO_TICKS(CONFIG_RLCD_SELFTEST_DWELL_SEC * 1000));
        }
    }
    ESP_LOGW(TAG, "自检结束，继续正常启动（下面会构建界面）");
#endif  /* CONFIG_RLCD_SELFTEST_PATTERN_ONLY */

#endif  /* CONFIG_RLCD_SELFTEST */

#ifdef APP_LVGL_NO_RENDER_TASK
    ESP_LOGW(TAG, "       APP_LVGL_NO_RENDER_TASK 已定义 → 不创建渲染任务");
    bsp_lvgl_set_create_task(false);
#endif
    ESP_ERROR_CHECK(bsp_lvgl_init());
    bsp_lvgl_set_activity_probe(app_is_active_probe);

#ifndef APP_SKIP_UI
    if (bsp_lvgl_lock(-1)) {
        ui_boot_progress_init();
        bsp_lvgl_unlock();
    }
#endif

    char post_buf[96];
    char hdr_cpu[96];
    char hdr_mem[96];

    /* ---- POST 0: CPU / Flash / 复位原因 ------------------------------- */
    esp_chip_info_t chip = {0};
    esp_chip_info(&chip);
    uint32_t flash_bytes = 0;
    (void)esp_flash_get_size(NULL, &flash_bytes);
    const unsigned flash_mb = (unsigned)(flash_bytes / (1024U * 1024U));
    const int cpu_mhz = pm_ctl_cpu_mhz();
    (void)snprintf(hdr_cpu, sizeof(hdr_cpu),
                   "CPU: ESP32-S3 r%u.%u  %dMHz x%u  Flash:%uMB  RST:%s",
                   (unsigned)(chip.revision / 100), (unsigned)(chip.revision % 100),
                   cpu_mhz, (unsigned)chip.cores, flash_mb, reset_reason_name(rst));
    (void)snprintf(post_buf, sizeof(post_buf),
                   "ESP32-S3 r%u.%u %dMHz x%u  Flash %uMB",
                   (unsigned)(chip.revision / 100), (unsigned)(chip.revision % 100),
                   cpu_mhz, (unsigned)chip.cores, flash_mb);
    ui_boot_progress_set_header(hdr_cpu, NULL);
    ui_boot_progress_post(0, "CPU / 复位", post_buf, UI_BOOT_OK);
    ui_boot_progress_set_footer(8, "POST: 校验内存与栈安全...");

    /* ---- POST 1: 内存堆完整性 & DRAM/PSRAM 容量 ----------------------- */
    const bool heap_ok_0 = heap_check("boot_post");
    const size_t dram_free_kb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024U;
    const size_t dram_tot_kb = heap_caps_get_total_size(MALLOC_CAP_INTERNAL) / 1024U;
    const size_t psram_free_mb10 = (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) * 10U) / (1024U * 1024U);
    const size_t psram_tot_mb10 = (heap_caps_get_total_size(MALLOC_CAP_SPIRAM) * 10U) / (1024U * 1024U);
    (void)snprintf(hdr_mem, sizeof(hdr_mem),
                   "MEM: DRAM %u/%uKB  PSRAM %u.%u/%u.%uMB  HEAP:%s",
                   (unsigned)dram_free_kb, (unsigned)dram_tot_kb,
                   (unsigned)(psram_free_mb10 / 10U), (unsigned)(psram_free_mb10 % 10U),
                   (unsigned)(psram_tot_mb10 / 10U), (unsigned)(psram_tot_mb10 % 10U),
                   heap_ok_0 ? "OK" : "FAIL");
    ui_boot_progress_set_header(NULL, hdr_mem);
    (void)snprintf(post_buf, sizeof(post_buf),
                   "DRAM %uK / PSRAM %u.%uM 校验%s",
                   (unsigned)dram_free_kb,
                   (unsigned)(psram_free_mb10 / 10U), (unsigned)(psram_free_mb10 % 10U),
                   heap_ok_0 ? "正常" : "失败");
    ui_boot_progress_post(1, "内存堆校验", post_buf, heap_ok_0 ? UI_BOOT_OK : UI_BOOT_FAIL);
    app_health_ok = heap_ok_0 && app_health_ok;
    ui_boot_progress_set_footer(16, "POST: 检查任务栈水位...");

    /* ---- POST 2: 任务栈安全检查 --------------------------------------- */
    const UBaseType_t main_hwm = uxTaskGetStackHighWaterMark(NULL);
    const bool stack_safe = (main_hwm >= 1024U);
    (void)snprintf(post_buf, sizeof(post_buf),
                   "main 栈余 %uB / %uB  安全",
                   (unsigned)main_hwm, (unsigned)CONFIG_ESP_MAIN_TASK_STACK_SIZE);
    ui_boot_progress_post(2, "任务栈安全", post_buf, stack_safe ? UI_BOOT_OK : UI_BOOT_WARN);
    ui_boot_progress_set_footer(24, "POST: 读取 NVS 配置...");

    /* ---- POST 3: NVS 与配置 ------------------------------------------- */
    const esp_err_t nvs_err = net_config_nvs_init();
    if (nvs_err != ESP_OK) {
        app_health_ok = false;
        ESP_LOGW(TAG, "       NVS 初始化失败: %s（配置将使用默认值）", esp_err_to_name(nvs_err));
    }
    static app_config_t cfg;   /* static：不占主任务栈 */
    net_config_load(&cfg);
    net_apply_timezone(APP_TIMEZONE);
    (void)snprintf(post_buf, sizeof(post_buf),
                   "NVS %s · RLCD 400x300 / LVGL %d.%d",
                   nvs_err == ESP_OK ? "正常" : "降级",
                   LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR);
    ui_boot_progress_post(3, "NVS / 配置", post_buf, nvs_err == ESP_OK ? UI_BOOT_OK : UI_BOOT_WARN);
    ui_boot_progress_set_footer(32, "POST: 检测 SD 卡与日程...");

    /* ---- POST 4: SD 卡存储与日程 -------------------------------------- */
    ui_boot_progress_post(4, "SD 卡存储", "正在挂载 FATFS...", UI_BOOT_RUN);
    const esp_err_t sd_err = bsp_sdcard_init();
    sd_log_start();
    const esp_err_t sched_err = scheduler_init();
    if (sched_err != ESP_OK) {
        app_health_ok = false;
        ESP_LOGW(TAG, "       scheduler_init 失败: %s", esp_err_to_name(sched_err));
    }
    if (sd_err == ESP_OK) {
        uint64_t sd_tot = 0, sd_free = 0;
        if (bsp_sdcard_usage(&sd_tot, &sd_free) && sd_tot > 0) {
            const unsigned tot_gb10 = (unsigned)((sd_tot * 10ULL) / (1024ULL * 1024ULL * 1024ULL));
            const unsigned free_gb10 = (unsigned)((sd_free * 10ULL) / (1024ULL * 1024ULL * 1024ULL));
            (void)snprintf(post_buf, sizeof(post_buf),
                           "%u.%uGB (余%u.%uGB) · %u条日程",
                           tot_gb10 / 10U, tot_gb10 % 10U,
                           free_gb10 / 10U, free_gb10 % 10U,
                           (unsigned)scheduler_count());
        } else {
            (void)snprintf(post_buf, sizeof(post_buf),
                           "%lluMB · %u条日程",
                           (unsigned long long)(bsp_sdcard_capacity_bytes() / (1024ULL * 1024ULL)),
                           (unsigned)scheduler_count());
        }
        ui_boot_progress_post(4, "SD 卡存储", post_buf, UI_BOOT_OK);
    } else {
        ui_boot_progress_post(4, "SD 卡存储", "未检测到 SD 卡，使用内置资源", UI_BOOT_WARN);
    }
    ui_boot_progress_set_footer(42, "POST: 加载中文字库到 PSRAM...");

    /* ---- POST 5: 中文字库加载 ----------------------------------------- */
    ui_boot_progress_post(5, "中文字库", "读取 cn_11/14/16/18b...", UI_BOOT_RUN);
#ifndef APP_SKIP_UI
    ui_fonts_init();
    const int fonts_ok = ui_fonts_loaded_count();
    (void)snprintf(post_buf, sizeof(post_buf),
                   "%d/4 已载入 PSRAM%s",
                   fonts_ok, fonts_ok == 4 ? "" : "（部分回退 cn_12）");
    ui_boot_progress_post(5, "中文字库", post_buf, fonts_ok == 4 ? UI_BOOT_OK : UI_BOOT_WARN);
#else
    ui_boot_progress_post(5, "中文字库", "已跳过 (APP_SKIP_UI)", UI_BOOT_WARN);
#endif
    ui_boot_progress_set_footer(52, "POST: 扫描 I2C 总线...");

    /* ---- POST 6: I2C 总线扫描 ----------------------------------------- */
    ui_boot_progress_post(6, "I2C 总线", "扫描 400kHz 总线设备...", UI_BOOT_RUN);
    const esp_err_t i2c_err = bsp_i2c_init();
    int i2c_found = 0;
    if (i2c_err == ESP_OK) {
        i2c_found = bsp_i2c_scan();
        (void)snprintf(post_buf, sizeof(post_buf), "400kHz · 探测到 %d 个设备", i2c_found);
        ui_boot_progress_post(6, "I2C 总线", post_buf, i2c_found > 0 ? UI_BOOT_OK : UI_BOOT_WARN);
    } else {
        ESP_LOGE(TAG, "I2C 初始化失败，跳过 RTC / 温湿度");
        ui_boot_progress_post(6, "I2C 总线", "总线初始化失败", UI_BOOT_FAIL);
    }
    ui_boot_progress_set_footer(60, "POST: 自检 RTC 与温湿度传感器...");

    /* ---- POST 7: RTC + SHTC3 传感器实测 ------------------------------- */
    bool rtc_ok = false;
    bool shtc3_ok = false;
    float init_t = 0.0f, init_h = 0.0f;
    if (i2c_err == ESP_OK) {
        if (bsp_rtc_init() == ESP_OK && bsp_rtc_is_valid()) {
            (void)bsp_rtc_load_into_system();
            rtc_ok = true;
        } else {
            ESP_LOGW(TAG, "RTC 时间不可信（备用电池缺失或曾掉电），等后台 SNTP 校时");
        }
        if (bsp_shtc3_init() == ESP_OK && bsp_shtc3_read(&init_t, &init_h) == ESP_OK) {
            app_state_set_indoor(init_t, init_h, true);
            shtc3_ok = true;
        } else {
            ESP_LOGW(TAG, "SHTC3 初始化或首读失败");
        }
    }
    if (shtc3_ok) {
        const int t10 = (int)(init_t * 10.0f + (init_t >= 0 ? 0.5f : -0.5f));
        const int abs_t = (t10 < 0) ? -t10 : t10;
        (void)snprintf(post_buf, sizeof(post_buf),
                       "SHTC3 %s%d.%d℃/%d%% · RTC%s",
                       (t10 < 0) ? "-" : "", abs_t / 10, abs_t % 10,
                       (int)(init_h + 0.5f), rtc_ok ? "有效" : "待校时");
    } else {
        (void)snprintf(post_buf, sizeof(post_buf),
                       "SHTC3 失败 · RTC%s", rtc_ok ? "有效" : "待校时");
    }
    ui_boot_progress_post(7, "传感器/RTC", post_buf, (shtc3_ok && rtc_ok) ? UI_BOOT_OK : UI_BOOT_WARN);
    ui_boot_progress_set_footer(68, "POST: 检测电池 ADC 与供电...");

    /* ---- POST 8: 电源与电池 ADC --------------------------------------- */
    bool batt_ok = false;
    float init_v = 0.0f;
    uint8_t init_pct = 0;
    if (bsp_battery_init() == ESP_OK && bsp_battery_sample(&init_v, &init_pct) == ESP_OK) {
        app_state_set_power(init_v, init_pct, bsp_battery_is_charging(), true);
        batt_ok = true;
    } else {
        ESP_LOGW(TAG, "电池 ADC 初始化或采样失败");
    }
    (void)power_source_init();
    if (batt_ok) {
        const int mv10 = (int)(init_v * 100.0f + 0.5f);
        (void)snprintf(post_buf, sizeof(post_buf),
                       "%d.%02dV  %u%%  ADC 正常",
                       mv10 / 100, mv10 % 100, (unsigned)init_pct);
    } else {
        (void)snprintf(post_buf, sizeof(post_buf), "ADC 采样异常");
    }
    ui_boot_progress_post(8, "电源 / ADC", post_buf, batt_ok ? UI_BOOT_OK : UI_BOOT_WARN);
    ui_boot_progress_set_footer(76, "POST: 初始化音频编解码...");

    /* ---- POST 9: ES7210 + ES8311 音频编解码 --------------------------- */
    ui_boot_progress_post(9, "音频编解码", "初始化 ES7210/ES8311...", UI_BOOT_RUN);
    const esp_err_t aud_err = bsp_audio_init();
    if (aud_err == ESP_OK) {
        ui_boot_progress_post(9, "音频编解码", "ES7210+ES8311 · 16kHz双麦", UI_BOOT_OK);
    } else {
        app_health_ok = false;
        ESP_LOGE(TAG, "板载音频初始化失败");
        ui_boot_progress_post(9, "音频编解码", "编解码初始化失败", UI_BOOT_FAIL);
    }
    ui_boot_progress_set_footer(84, "POST: 加载 ESP-SR 离线模型...");

    /* ---- POST 10: ESP-SR 离线语音神经网络预加载 ----------------------- */
    ui_boot_progress_post(10, "ESP-SR模型", "加载 NSNet2/VAD/MN7...", UI_BOOT_RUN);
    bool sr_ok = false;
    if (aud_err == ESP_OK) {
        /* 趁 Wi-Fi/BLE 尚未启动（内部 RAM 空闲 ~190 KB）完成模型加载与 FST 构建 */
        (void)voice_engine_preload();
        voice_runtime_status_t vst;
        voice_engine_get_status(&vst);
        sr_ok = vst.sr_ready;
        app_health_ok = heap_check("esp_sr") && app_health_ok;
    }
    ui_boot_progress_post(10, "ESP-SR模型",
                          sr_ok ? "NSNet2+VAD+MN7 离线就绪" : "模型未就绪（不影响基础显示）",
                          sr_ok ? UI_BOOT_OK : UI_BOOT_WARN);
    ui_boot_progress_set_footer(92, "POST: 构建主界面与最终堆校验...");

    /* ---- POST 11: 主界面构建 + 按键 + 传感器任务 + 最终堆/栈复核 ------ */
#ifndef APP_SKIP_UI
    if (bsp_lvgl_lock(-1)) {
        (void)ui_init();
        ui_boot_progress_show();
        bsp_lvgl_unlock();
    } else {
        app_health_ok = false;
        ESP_LOGE(TAG, "无法取得 LVGL 锁，界面未初始化");
    }
#endif
    bsp_button_init(on_button, NULL);
    app_health_ok = create_task_tracked(sensor_task, "sensors", 8192, NULL, 4, 0) && app_health_ok;

    const bool final_heap_ok = heap_check("post_done");
    app_health_ok = final_heap_ok && app_health_ok;
    const size_t dram_after_kb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024U;
    const size_t psram_after_mb10 = (heap_caps_get_free_size(MALLOC_CAP_SPIRAM) * 10U) / (1024U * 1024U);
    (void)snprintf(hdr_mem, sizeof(hdr_mem),
                   "MEM: DRAM %u/%uKB  PSRAM %u.%u/%u.%uMB  HEAP:%s",
                   (unsigned)dram_after_kb, (unsigned)dram_tot_kb,
                   (unsigned)(psram_after_mb10 / 10U), (unsigned)(psram_after_mb10 % 10U),
                   (unsigned)(psram_tot_mb10 / 10U), (unsigned)(psram_tot_mb10 % 10U),
                   final_heap_ok ? "OK" : "FAIL");
    ui_boot_progress_set_header(NULL, hdr_mem);

    (void)snprintf(post_buf, sizeof(post_buf),
                   "KEY/BOOT · 堆安全 · 栈余%uB",
                   (unsigned)uxTaskGetStackHighWaterMark(NULL));
    ui_boot_progress_post(11, "界面 / 安全", post_buf, final_heap_ok ? UI_BOOT_OK : UI_BOOT_FAIL);
    ui_boot_progress_set_footer(100, "POST 通过 · 网络后台静默连接");

    /* 停留 1.2 秒展示完整 BIOS POST 结论，随后立刻进入主界面（不再阻塞等待网络） */
    vTaskDelay(pdMS_TO_TICKS(1200));
#ifndef APP_SKIP_UI
    ui_start_boot_anim();
    if (bsp_lvgl_lock(-1)) {
        ui_present_main();
        bsp_lvgl_unlock();
    }
#endif

    /* ---- 后台静默拉起所有网络服务（状态栏小点 + 轮替文字实时反映状态） - */
    ESP_LOGI(TAG, "[后台静默] 启动 Wi-Fi / NTP / 天气 / MQTT / BLE / Web / 语音");
#ifndef APP_SKIP_NET
    weather_client_init(&cfg);
    (void)quota_client_init();
    (void)utodo_client_init();
    (void)proactive_alert_init();
    const esp_err_t wifi_err = net_wifi_start(&cfg);
    if (wifi_err != ESP_OK) {
        app_health_ok = false;
        ESP_LOGE(TAG, "       WiFi 初始化失败: %s", esp_err_to_name(wifi_err));
    }
    net_time_start(APP_TIMEZONE, NULL, NULL);
#if CONFIG_APP_ELEC_ENABLE
    if (electricity_start() != ESP_OK) {
        ESP_LOGW(TAG, "       电费 MQTT 任务启动失败（界面将显示 --）");
    }
#endif
#if CONFIG_APP_BLE_ENABLE
    if (net_ble_start("RLCD-Assistant") != ESP_OK) {
        app_health_ok = false;
        ESP_LOGE(TAG, "       BLE GATT 启动失败");
    }
#endif
#endif
#if CONFIG_APP_WEB_ENABLE
    if (web_server_start(CONFIG_APP_WEB_PORT) != ESP_OK) {
        app_health_ok = false;
        ESP_LOGE(TAG, "       内置网页启动失败");
    }
#endif
#ifndef APP_SKIP_NET
    if (host_udp_start(HOST_UDP_DEFAULT_PORT) != ESP_OK ||
        host_audio_start(HOST_AUDIO_DEFAULT_PORT) != ESP_OK) {
        app_health_ok = false;
        ESP_LOGE(TAG, "       主机 UDP 接口启动失败");
    }
    app_health_ok = create_task_tracked(net_task, "net_ops", 16384, &cfg, 4, 0) && app_health_ok;
    if (voice_engine_start() != ESP_OK) {
        ESP_LOGW(TAG, "       板端独立语音引擎启动失败（不影响基础功能）");
    }
#endif
    app_health_ok = heap_check("net_bg") && app_health_ok;

    if (app_health_ok) {
        ota_mark_healthy();
    } else {
        ESP_LOGE(TAG, "关键初始化失败，本次不标记 OTA 健康（保留回滚机会）");
    }

    ESP_LOGI(TAG, "初始化完成，进入运行状态（主频 %d MHz）", pm_ctl_cpu_mhz());
    ESP_LOGW(TAG, "  上次复位原因: %s (%d)", reset_reason_name(rst), (int)rst);
    ESP_LOGI(TAG, "  内部 RAM 空闲: %u B / 最小 %u B",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    ESP_LOGI(TAG, "  PSRAM   空闲: %u B", (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
} 
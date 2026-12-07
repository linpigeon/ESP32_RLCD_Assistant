/**
 * @file power_model.c
 * @brief 各部件功耗估算实现。
 *
 * 三条数据来源：
 *   1. **CPU 负载** —— FreeRTOS 运行时间统计（需要
 *      CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=y）。用两个 IDLE 任务的
 *      runtime 计数器增量除以墙钟增量，得到空闲比例；剩下的就是负载。
 *      注意 ESP32-S3 是双核，`ulTaskGetIdleRunTimeCounter()` 只给"当前核"，
 *      所以这里走 `uxTaskGetSystemState()` 把两个 IDLE 都加起来。
 *   2. **刷屏占空比** —— bsp_display 里累计的"刷屏次数 / 刷屏总耗时"。
 *   3. **WiFi / 蓝牙状态** —— app_state 快照 + 编译期开关。
 *
 * 常数全部集中在下面的宏里，来自 ESP32-S3 数据手册与 ST7305 手册的典型值，
 * 单位 mA（3.3 V / 25 ℃）。**有实测值之后只改这一组。**
 */

#include "power_model.h"

#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "app_state.h"
#include "bsp_display.h"
#include "bsp_lvgl.h"
#include "pm_ctl.h"

static const char *TAG = "pwr";

/* ==========================================================================
 * 估算常数（mA @3.3V，25℃）
 * ========================================================================== */

/* --- CPU + 系统 --- */
#define PWR_CPU_BASE_240      34.0f   /* 240 MHz 双核空闲 */
#define PWR_CPU_BASE_160      27.0f
#define PWR_CPU_BASE_80       20.0f
#define PWR_CPU_LOAD_FULL     14.0f   /* 满载比空载多出来的增量 */

/* --- Wi-Fi --- */
#define PWR_WIFI_OFF           0.2f   /* 射频关 */
#define PWR_WIFI_PS_MIN       18.0f   /* WIFI_PS_MIN_MODEM（当前配置） */
#define PWR_WIFI_PS_MAX       12.0f   /* 更深的 modem sleep */
#define PWR_WIFI_ACTIVE       95.0f   /* 关掉省电、或大量收发时 */

/* --- 蓝牙广播（100~150ms 间隔）--- */
#define PWR_BLE_OFF            0.05f
#define PWR_BLE_SLEEP          1.5f   /* 开了 BT modem sleep */
#define PWR_BLE_NOSLEEP       25.0f   /* 没开：控制器 freq 常开 */

/* --- 屏幕（ST7305，含模块升压）---
 * ★ 不能按"刷屏耗时 / 窗口"算占空：SPI 是 DMA 异步的，函数返回时传输刚开始，
 *   实测占空永远是 0%。正确算法是"每次整帧刷新的电荷量"：
 *     12ms × 45mA ≈ 540 mA·ms（全屏 SPI 12ms @10MHz + 面板更新 + 升压）
 *   1 次/秒 ⇒ 平均 0.54 mA。
 */
#define PWR_DISP_IDLE          8.0f   /* HPM 常刷（0x38）+ 升压底噪 */
#define PWR_DISP_MAS_PER_FRAME 540.0f /* mA·ms / 每次整帧刷新 */

/* --- 固定项 --- */
#define PWR_PSRAM              5.0f   /* Octal 80 MHz，含 LVGL 双缓冲访问 */
#define PWR_MISC               3.0f   /* LDO 静态、SHT30、ADC、RTC、按键上拉 */

/* ==========================================================================
 * 编译期能力（决定"可优化"那一栏怎么算）
 * ========================================================================== */
#ifdef CONFIG_BT_CTRL_MODEM_SLEEP
#define PWR_HAS_BT_SLEEP       1
#else
#define PWR_HAS_BT_SLEEP       0
#endif

#ifdef CONFIG_PM_ENABLE
#define PWR_HAS_PM             1
#else
#define PWR_HAS_PM             0
#endif

/* ==========================================================================
 * 采样状态
 * ========================================================================== */
static int64_t  s_last_us;          /* 上次采样的墙钟（us） */
static uint32_t s_last_idle;        /* 上次两个 IDLE 任务的 runtime 之和（us） */
static uint32_t s_last_idle_a;      /* 核 0 的 IDLE runtime */
static uint32_t s_last_idle_b;      /* 核 1 的 IDLE runtime */
static uint32_t s_last_flush_cnt;
static uint32_t s_last_flush_us;
static uint32_t s_last_render_cnt;
static uint32_t s_last_render_us;
static power_report_t s_rep;        /* 上一次的结果（s_rep_mux 保护） */
static SemaphoreHandle_t s_rep_mux = NULL;  /* 采样与快照共用，避免结构体撕裂 */

static void power_model_ensure_mux(void)
{
    if (s_rep_mux == NULL) {
        s_rep_mux = xSemaphoreCreateMutex();
    }
}

/** 抓一次任务表。返回任务数（最多 max 个）。 */
static UBaseType_t tasks_snapshot(TaskStatus_t *st, UBaseType_t max)
{
    return uxTaskGetSystemState(st, max, NULL);
}

/** 上一帧的任务计数器，用于算增量（按名字匹配）。 */
typedef struct {
    char     name[PWR_TASK_NAME];
    uint32_t last;
} task_prev_t;

#define PWR_TASK_SLOTS  20
static task_prev_t s_prev[PWR_TASK_SLOTS];
static int         s_prev_n;

/** 当前主频（开了 DFS 会实时变）。 */
static int cpu_mhz_now(void)
{
    int avg = pm_ctl_cpu_mhz();
    pm_ctl_freq_stats(&avg, NULL, NULL);
    return avg;
}

static float cpu_base_ma(int mhz)
{
    if (mhz >= 240) {
        return PWR_CPU_BASE_240;
    }
    if (mhz >= 160) {
        return PWR_CPU_BASE_160;
    }
    return PWR_CPU_BASE_80;
}

const char *power_model_note(void)
{
    return "模型估算：CPU 负载与刷屏占空比来自运行时统计，其余按手册典型值";
}

static void sample_internal_locked(void);

/* 任务栈登记表：name → 申请字数（FreeRTOS 只给"剩余字数"） */
#define PWR_STACK_SLOTS  16
static struct {
    char     name[PWR_TASK_NAME];
    uint16_t words;
} s_stack_tab[PWR_STACK_SLOTS];
static int s_stack_n;

void power_model_note_stack(const char *name, uint32_t words)
{
    if (name == NULL || s_stack_n >= PWR_STACK_SLOTS) {
        return;
    }
    for (int i = 0; i < s_stack_n; i++) {          /* 重名则覆盖 */
        if (strncmp(s_stack_tab[i].name, name, PWR_TASK_NAME - 1) == 0) {
            s_stack_tab[i].words = (uint16_t)words;
            return;
        }
    }
    (void)strlcpy(s_stack_tab[s_stack_n].name, name, sizeof(s_stack_tab[s_stack_n].name));
    s_stack_tab[s_stack_n].words = (uint16_t)words;
    s_stack_n++;
}

static uint16_t stack_words_of(const char *name)
{
    for (int i = 0; i < s_stack_n; i++) {
        if (strncmp(s_stack_tab[i].name, name, PWR_TASK_NAME - 1) == 0) {
            return s_stack_tab[i].words;
        }
    }
    return 0;
}

esp_err_t power_model_init(void)
{
    power_model_ensure_mux();
    if (s_rep_mux == NULL) {
        ESP_LOGE(TAG, "创建功耗模型互斥锁失败");
        return ESP_ERR_NO_MEM;
    }
    /* 不建自己的定时器：采样由 sensors 任务的 1 Hz 心跳驱动（power_model_tick）。
     * 目的：减少一个周期唤醒源 —— 每次唤醒在 DFS 下都要付升频/降频开销。 */
    ESP_LOGI(TAG, "功耗模型就绪（由系统心跳驱动）：%s", power_model_note());
    return ESP_OK;
}

/** 采样入口：串行化 sensors 的 1Hz tick 与 httpd 的按需采样。 */
static void sample_internal(void)
{
    power_model_ensure_mux();
    if (s_rep_mux == NULL ||
        xSemaphoreTake(s_rep_mux, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }
    sample_internal_locked();
    xSemaphoreGive(s_rep_mux);
}

void power_model_tick(void)
{
    sample_internal();
}

power_report_t power_model_sample(void)
{
    power_model_ensure_mux();

    power_report_t out;
    memset(&out, 0, sizeof(out));
    if (s_rep_mux == NULL ||
        xSemaphoreTake(s_rep_mux, pdMS_TO_TICKS(100)) != pdTRUE) {
        return out;
    }
    if (s_rep.hist_len == 0) {
        sample_internal_locked();   /* 还没采过（定时器没起来）就先采一次 */
    }
    out = s_rep;                    /* 拷贝一份，调用方拿到一致快照 */
    xSemaphoreGive(s_rep_mux);
    return out;
}

#define PWR_TASK_SNAPSHOT_MAX 32

typedef struct {
    TaskStatus_t   st[PWR_TASK_SNAPSHOT_MAX];
    app_snapshot_t snap;
    power_report_t r;
} power_scratch_t;

static power_scratch_t *s_scratch = NULL;

/** 真正的采样（要求已持 s_rep_mux；不做网络/Flash 等阻塞操作）。 */
static void sample_internal_locked(void)
{
    if (s_scratch == NULL) {
        s_scratch = heap_caps_malloc(sizeof(*s_scratch), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_scratch == NULL) {
            s_scratch = heap_caps_malloc(sizeof(*s_scratch), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
        if (s_scratch == NULL) {
            return;
        }
    }

    const int64_t now = esp_timer_get_time();

    /* 一次抓表，idle 汇总和按任务的增量都用它 */
    TaskStatus_t *st = s_scratch->st;
    const UBaseType_t st_n = tasks_snapshot(st, PWR_TASK_SNAPSHOT_MAX);
    uint32_t idle_now = 0;
    uint32_t idle_a = 0, idle_b = 0;
    for (UBaseType_t i = 0; i < st_n; i++) {
        if (st[i].pcTaskName != NULL && strncmp(st[i].pcTaskName, "IDLE", 4) == 0) {
            idle_now += st[i].ulRunTimeCounter;
            /* IDLE0 / IDLE1（单核时只有一个 IDLE） */
            const char *nm = st[i].pcTaskName;
            const size_t n = strlen(nm);
            if (n > 0 && nm[n - 1] == '0') {
                idle_a += st[i].ulRunTimeCounter;
            } else {
                idle_b += st[i].ulRunTimeCounter;
            }
        }
    }
    if (st_n == 0) {
        return;
    }

    uint32_t flush_cnt = 0, flush_us = 0;
    bsp_display_get_flush_stats(&flush_cnt, &flush_us);

    uint32_t render_cnt = 0, render_us = 0;
    bsp_lvgl_get_render_stats(&render_cnt, &render_us);

    /* ---- 采样窗口 ------------------------------------------------------ */
    const int64_t dt_us = (s_last_us == 0) ? 0 : (now - s_last_us);
    if (s_last_us != 0 && dt_us < 200000) {
        return;                     /* 间隔太短，噪声大，沿用上次的 */
    }

    int load_pct = 50;              /* 第一次采样没有基准，先给个中性值 */
    if (dt_us > 0) {
        /* ★ 双核：两个 IDLE 任务的 runtime 之和每秒最多涨 2×dt，
         *   分母必须乘核数，否则 idle_pct 会算成 200%，负载恒为 0。 */
        const uint32_t di = idle_now - s_last_idle;
        const int64_t capacity = dt_us * (int64_t)portNUM_PROCESSORS;
        int idle_pct = (int)(((int64_t)di * 100) / capacity);
        if (idle_pct < 0) {
            idle_pct = 0;
        }
        if (idle_pct > 100) {
            idle_pct = 100;
        }
        load_pct = 100 - idle_pct;
    }

    /* ---- 刷屏 / 渲染统计 ----------------------------------------------- */
    int flush_per_s = 0;
    int render_per_s = 0;
    int render_avg_ms = 0;
    if (dt_us > 0) {
        flush_per_s = (int)(((int64_t)(flush_cnt - s_last_flush_cnt) * 1000000) / dt_us);
        const uint32_t drc = render_cnt - s_last_render_cnt;
        const uint32_t dru = render_us - s_last_render_us;
        render_per_s = (int)(((int64_t)drc * 1000000) / dt_us);
        if (drc > 0) {
            render_avg_ms = (int)(dru / drc / 1000);
        }
    }

    /* ---- 按任务的 CPU 占用（降序取前 8，剔除 IDLE*）-------------------- */
    static pwr_task_t top[PWR_TASK_MAX];
    int top_n = 0;
    if (dt_us > 0) {
        for (UBaseType_t i = 0; i < st_n; i++) {
            const char *nm = st[i].pcTaskName;
            if (nm == NULL || strncmp(nm, "IDLE", 4) == 0) {
                continue;
            }
            /* 找上一帧同名任务的计数器 */
            uint32_t prev = st[i].ulRunTimeCounter;      /* 没找到就当没变化 */
            bool found = false;
            for (int k = 0; k < s_prev_n; k++) {
                if (strncmp(s_prev[k].name, nm, PWR_TASK_NAME - 1) == 0) {
                    prev = s_prev[k].last;
                    found = true;
                    break;
                }
            }
            if (!found) {
                continue;                                 /* 新任务：这一帧不算，下一帧再说 */
            }
            const uint32_t d = st[i].ulRunTimeCounter - prev;   /* 32 位回绕也正确 */
            /* 分母同样乘核数：这样"各任务之和"能对得上顶部的 CPU 百分比。
             * 单核跑满的任务在这里最多显示 50%。 */
            const float pct = (float)((double)d * 100.0 /
                                      ((double)dt_us * (double)portNUM_PROCESSORS));
            if (pct < 0.3f) {
                continue;                                 /* 太小的不进榜，省得刷屏 */
            }
            /* 插入排序，保持降序 */
            int pos = top_n;
            while (pos > 0 && top[pos - 1].pct < pct) {
                if (pos < PWR_TASK_MAX) {
                    top[pos] = top[pos - 1];
                }
                pos--;
            }
            if (pos < PWR_TASK_MAX) {
                (void)strlcpy(top[pos].name, nm, sizeof(top[pos].name));
                top[pos].pct = pct;
                top[pos].stack_free = (uint16_t)st[i].usStackHighWaterMark;
                top[pos].stack_total = stack_words_of(nm);
                if (top_n < PWR_TASK_MAX) {
                    top_n++;
                }
            }
        }
    }

    /* 更新"上一帧"表 */
    s_prev_n = 0;
    for (UBaseType_t i = 0; i < st_n && s_prev_n < PWR_TASK_SLOTS; i++) {
        if (st[i].pcTaskName == NULL) {
            continue;
        }
        (void)strlcpy(s_prev[s_prev_n].name, st[i].pcTaskName, sizeof(s_prev[s_prev_n].name));
        s_prev[s_prev_n].last = st[i].ulRunTimeCounter;
        s_prev_n++;
    }

    /* 每核空闲比例（独立于总量，用来看"哪个核不睡"） */
    int idle0_pct = -1, idle1_pct = -1;
    if (dt_us > 0) {
        idle0_pct = (int)(((int64_t)(idle_a - s_last_idle_a) * 100) / dt_us);
        idle1_pct = (int)(((int64_t)(idle_b - s_last_idle_b) * 100) / dt_us);
        if (idle0_pct < 0) idle0_pct = 0;
        if (idle0_pct > 100) idle0_pct = 100;
        if (idle1_pct < 0) idle1_pct = 0;
        if (idle1_pct > 100) idle1_pct = 100;
    }
    s_last_idle_a = idle_a;
    s_last_idle_b = idle_b;

    s_last_us = now;
    s_last_idle = idle_now;
    s_last_flush_cnt = flush_cnt;
    s_last_flush_us = flush_us;
    s_last_render_cnt = render_cnt;
    s_last_render_us = render_us;

    /* ---- 主频：用 PM 模式统计算"时间加权平均" -------------------------
     * 瞬时值不可用：任何任务被唤醒时中断都先把 rtos 锁拿回去，
     * 那一刻读到的必然是 240（观测者效应，实测踩过）。 */
    int mhz_sample = cpu_mhz_now();     /* 已是平均值 */
    int p80 = 0, p240 = 0;
    pm_ctl_freq_stats(&mhz_sample, &p80, &p240);

    /* ---- 模块状态 ------------------------------------------------------ */
    app_snapshot_t *snap = &s_scratch->snap;
    app_state_snapshot(snap);
    const bool wifi_on = (snap->net.wifi_state == NET_STATE_CONNECTED);
    const bool ble_on = snap->net.ble_advertising;
    const int  mhz = mhz_sample;

    /* ---- 分项估算 ------------------------------------------------------ */
    power_report_t *r = &s_scratch->r;
    memset(r, 0, sizeof(*r));

    r->block[0] = (pwr_block_t){ "cpu",  "CPU / 系统",
                                 cpu_base_ma(mhz) + (float)load_pct * PWR_CPU_LOAD_FULL / 100.0f,
                                 true };
    r->block[1] = (pwr_block_t){ "wifi", "Wi-Fi",
                                 wifi_on ? PWR_WIFI_PS_MIN : PWR_WIFI_OFF, wifi_on };
    r->block[2] = (pwr_block_t){ "ble",  "蓝牙广播",
                                 !ble_on ? PWR_BLE_OFF
                                         : (PWR_HAS_BT_SLEEP ? PWR_BLE_SLEEP : PWR_BLE_NOSLEEP),
                                 ble_on };
    r->block[3] = (pwr_block_t){ "disp", "屏幕刷新",
                                 PWR_DISP_IDLE +
                                     (float)flush_per_s * PWR_DISP_MAS_PER_FRAME / 1000.0f,
                                 true };
    r->block[4] = (pwr_block_t){ "psram", "PSRAM", PWR_PSRAM, true };
    r->block[5] = (pwr_block_t){ "misc",  "其它（传感器等）", PWR_MISC, true };

    float total = 0.0f;
    for (int i = 0; i < PWR_BLOCK_COUNT; i++) {
        total += r->block[i].ma;
    }

    /* ---- "还能省多少"：只算已经确认有效的两项 -------------------------- */
    float save = 0.0f;
    if (ble_on && !PWR_HAS_BT_SLEEP) {
        save += PWR_BLE_NOSLEEP - PWR_BLE_SLEEP;      /* 开 BT modem sleep */
    }
    if (!PWR_HAS_PM) {
        save += 10.0f;                                /* 开 PM/DFS 的量级 */
    }

    r->total_ma = total;
    r->cpu_pct = load_pct;
    r->idle0_pct = idle0_pct;
    r->idle1_pct = idle1_pct;
    r->cpu_mhz = mhz;
    r->cpu_min_mhz = pm_ctl_min_mhz();
    r->cpu_cur_mhz = pm_ctl_recent_mhz();
    r->cpu_p80 = p80;
    r->cpu_p240 = p240;

    r->flush_per_s = flush_per_s;
    r->render_per_s = render_per_s;
    r->render_avg_ms = render_avg_ms;
    r->wifi_on = wifi_on;
    r->wifi_ps = true;                                 /* 固件固定走 MIN_MODEM */
    r->ble_on = ble_on;
    r->ble_sleep = PWR_HAS_BT_SLEEP != 0;
    r->pm_enabled = pm_ctl_enabled();
    r->saveable_ma = save;
    r->task_count = top_n;
    for (int i = 0; i < top_n; i++) {
        r->task[i] = top[i];
    }

    /* ---- 内存分项 ------------------------------------------------------ */
    r->mem_int_free_kb = (int)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024);
    r->mem_int_min_kb = (int)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024);
    r->mem_int_big_kb = (int)(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024);
    r->mem_psram_free_kb = (int)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024);
    r->mem_int_total_kb = (int)(heap_caps_get_total_size(MALLOC_CAP_INTERNAL) / 1024);
    r->mem_psram_total_kb = (int)(heap_caps_get_total_size(MALLOC_CAP_SPIRAM) / 1024);

    /* ---- 历史曲线（环形，按时间顺序输出）------------------------------ */
    static uint8_t  h_cpu[PWR_HIST_LEN];
    static uint8_t  h_c0[PWR_HIST_LEN];
    static uint8_t  h_c1[PWR_HIST_LEN];
    static uint16_t h_ma[PWR_HIST_LEN];
    static uint16_t h_mem[PWR_HIST_LEN];
    static int      h_pos;
    static int      h_n;

    h_cpu[h_pos] = (uint8_t)((load_pct < 0) ? 0 : ((load_pct > 100) ? 100 : load_pct));
    h_c0[h_pos] = (uint8_t)((idle0_pct < 0) ? 0 : (100 - idle0_pct));
    h_c1[h_pos] = (uint8_t)((idle1_pct < 0) ? 0 : (100 - idle1_pct));
    h_ma[h_pos] = (uint16_t)((total > 65535.0f) ? 65535 : (int)total);
    h_mem[h_pos] = (uint16_t)((r->mem_int_free_kb < 0) ? 0 : r->mem_int_free_kb);
    h_pos = (h_pos + 1) % PWR_HIST_LEN;
    if (h_n < PWR_HIST_LEN) {
        h_n++;
    }

    r->hist_len = h_n;
    for (int i = 0; i < h_n; i++) {
        const int k = (h_pos - h_n + i + PWR_HIST_LEN) % PWR_HIST_LEN;
        r->hist_cpu[i] = h_cpu[k];
        r->hist_c0[i] = h_c0[k];
        r->hist_c1[i] = h_c1[k];
        r->hist_ma[i] = h_ma[k];
        r->hist_mem_kb[i] = h_mem[k];
    }

    s_rep = *r;
}

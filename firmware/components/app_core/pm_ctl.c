/**
 * @file pm_ctl.c
 * @brief DFS 开关与频率查询。
 */

#include "pm_ctl.h"
#include "net_services.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "sdkconfig.h"

#if CONFIG_PM_ENABLE
/* FreeRTOS 头必须排在 esp_freertos_hooks.h 前面：portmacro.h 会用到
 * configRUN_TIME_COUNTER_TYPE，它由 FreeRTOSConfig.h 提供。 */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_pm.h"
#include "esp_private/esp_clk.h"
#include "esp_freertos_hooks.h"
#if CONFIG_PM_PROFILING
#include "esp_private/pm_impl.h"
#endif
#endif

/* idle 钩子计数（排障）：两个核各一个 */
static volatile uint32_t s_idle_hits[2];

#if CONFIG_PM_ENABLE
static bool idle_hook_cb(void)
{
    const int core = xPortGetCoreID();
    if (core >= 0 && core < 2) {
        s_idle_hits[core]++;
    }
    return true;            /* 返回 true 才允许 PM 继续 waiti */
}
#endif

static const char *TAG = "pm";

/* DFS 的频率上下限。下限 80 MHz 的考虑：
 *   · 与 PSRAM(80 MHz)/SPI flash 的时钟同源，低于 80 没有任何收益还会踩时序；
 *   · S3 支持 40/80/160/240，80 是"降频但不降外设"的那一档。 */
#define PM_MAX_MHZ   240
#define PM_MIN_MHZ   80

static bool s_enabled = false;

esp_err_t pm_ctl_start(void)
{
#if CONFIG_PM_ENABLE
    const esp_pm_config_t cfg = {
        .max_freq_mhz = PM_MAX_MHZ,
        .min_freq_mhz = PM_MAX_MHZ,     /* 插电固定 240（用户要求：不再用 DFS） */
        .light_sleep_enable = false,   /* 默认不开 light sleep（需要 tickless） */
    };
    const esp_err_t err = esp_pm_configure(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_pm_configure 失败: %s", esp_err_to_name(err));
        return err;
    }
    s_enabled = true;
    ESP_LOGI(TAG, "CPU 频率策略: 固定 %d MHz（插电不用 DFS），light sleep 关闭",
             PM_MAX_MHZ);

    /* 注册 idle 钩子计数器：挂在 esp_pm 的钩子之前，用来观察 idle 钩子链是否执行 */
    (void)esp_register_freertos_idle_hook_for_cpu(idle_hook_cb, 0);
#if CONFIG_FREERTOS_NUMBER_OF_CORES > 1
    (void)esp_register_freertos_idle_hook_for_cpu(idle_hook_cb, 1);
#endif
    return ESP_OK;
#else
    ESP_LOGW(TAG, "未编译 CONFIG_PM_ENABLE，CPU 频率固定");
    return ESP_OK;
#endif
}

int pm_ctl_cpu_mhz(void)
{
#if CONFIG_PM_ENABLE
    return esp_clk_cpu_freq() / 1000000;
#else
    return CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
#endif
}

/* 读一次 esp_pm 的模式累计时间（us）。
 * 注意：dump 是文本，只能解析；好在格式固定，1 Hz 一次开销可忽略。 */
/* 读数缓存：esp_pm 的 dump 是"格式化文本 + 解析"，一次 2~3ms，
 * 而 power_model 每秒要问两次（平均 + 最近）。缓存 500ms，两次共用一份。 */
static int64_t  s_cache_us;
static uint64_t s_cache_total_us;
static uint64_t s_cache_freq_us;
static int      s_cache_p80;
static int      s_cache_p240;

/* 累加：总微秒 + Σ(微秒 × MHz)。按行里解析出来的频率算，不假设档位名字。 */
static bool read_mode_times_uncached(uint64_t *total_us, uint64_t *freq_us,
                                     int *p80, int *p240)
{
    *total_us = 0;
    *freq_us = 0;
#if CONFIG_PM_ENABLE && CONFIG_PM_PROFILING
    char *buf = NULL;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    if (f == NULL) {
        return false;
    }
    esp_pm_impl_dump_stats(f);
    (void)fclose(f);
    if (buf == NULL) {
        return false;
    }
    const char *line = buf;
    while (line != NULL && *line != '\0') {
        const char *nl = strchr(line, '\n');
        char row[128];
        size_t n = (nl != NULL) ? (size_t)(nl - line) : strlen(line);
        if (n >= sizeof(row)) {
            n = sizeof(row) - 1;
        }
        memcpy(row, line, n);
        row[n] = '\0';

        char name[12] = {0};
        int freq = 0;
        unsigned long long us = 0;
        int pct = 0;
        if (sscanf(row, "%11s %d M %llu %d%%", name, &freq, &us, &pct) >= 3) {
            *total_us += (uint64_t)us;
            *freq_us += (uint64_t)us * (uint64_t)freq;
            /* 档位占比：按"实际频率"分类，而不是按档位名字 */
            if (p80 != NULL && p240 != NULL) {
                if (freq <= PM_MIN_MHZ) {
                    *p80 += pct;
                } else {
                    *p240 += pct;
                }
            }
        }
        line = (nl != NULL) ? (nl + 1) : NULL;
    }
    free(buf);
    return true;
#else
    (void)p80;
    (void)p240;
    return false;
#endif
}

static bool read_mode_times(uint64_t *total_us, uint64_t *freq_us, int *p80, int *p240)
{
    const int64_t now = esp_timer_get_time();
    if (s_cache_us == 0 || (now - s_cache_us) > 500000) {
        /* ★ p80 / p240 在解析函数里是 "+="（多行要相加），复用缓存前必须先清零 */
        s_cache_p80 = 0;
        s_cache_p240 = 0;
        if (!read_mode_times_uncached(&s_cache_total_us, &s_cache_freq_us,
                                      &s_cache_p80, &s_cache_p240)) {
            return false;
        }
        s_cache_us = now;
    }
    if (total_us != NULL) {
        *total_us = s_cache_total_us;
    }
    if (freq_us != NULL) {
        *freq_us = s_cache_freq_us;
    }
    if (p80 != NULL) {
        *p80 = s_cache_p80;
    }
    if (p240 != NULL) {
        *p240 = s_cache_p240;
    }
    return true;
}

int pm_ctl_recent_mhz(void)
{
    static uint64_t prev_total, prev_freq;
    uint64_t total = 0, freq_us = 0;
    if (!read_mode_times(&total, &freq_us, NULL, NULL)) {
        return pm_ctl_cpu_mhz();
    }
    const uint64_t dt = (total >= prev_total) ? (total - prev_total) : total;
    const uint64_t df = (freq_us >= prev_freq) ? (freq_us - prev_freq) : freq_us;
    prev_total = total;
    prev_freq = freq_us;
    /* 切换频率策略（esp_pm_configure）会重置模式计数器，此时差分出来的
     * 频率可能是 2670MHz 这种鬼数。窗口太短或结果离谱就退回累计平均值。 */
    if (dt < 100000) {                       /* < 100ms 的窗口不可信 */
        return pm_ctl_cpu_mhz();
    }
    const int mhz = (int)(df / dt);
    if (mhz < 20 || mhz > (CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ + 1)) {
        return pm_ctl_cpu_mhz();
    }
    return mhz;
}

void pm_ctl_freq_stats(int *avg_mhz, int *p80, int *p240)
{
    if (avg_mhz != NULL) {
        *avg_mhz = pm_ctl_cpu_mhz();
    }
    if (p80 != NULL) {
        *p80 = 0;
    }
    if (p240 != NULL) {
        *p240 = 0;
    }

    uint64_t total = 0, freq_us = 0;
    if (!read_mode_times(&total, &freq_us, p80, p240)) {
        return;
    }
    if (total > 0 && avg_mhz != NULL) {
        *avg_mhz = (int)(freq_us / total);
    }
}

void pm_ctl_dump(void)
{
#if CONFIG_PM_ENABLE && CONFIG_PM_PROFILING
    /* esp_pm 的两个 dump 都是往 FILE* 里 fprintf：先抓进内存再用 ESP_LOGI，
     * 这样网页「运行日志」也能看到（log_capture 只截 esp_log）。 */
    char *buf = NULL;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    if (f == NULL) {
        ESP_LOGW(TAG, "open_memstream 失败，无法 dump");
        return;
    }
    esp_pm_impl_dump_stats(f);
    esp_pm_dump_locks(f);
    (void)fclose(f);
    if (buf != NULL) {
        ESP_LOGI(TAG, "===== PM 状态 =====\n%s===== end =====", buf);
        free(buf);
    }
#else
    ESP_LOGW(TAG, "未开 CONFIG_PM_PROFILING，dump 不可用");
#endif
}

void pm_ctl_dump_timers(void)
{
    char *buf = NULL;
    size_t len = 0;
    FILE *f = open_memstream(&buf, &len);
    if (f == NULL) {
        return;
    }
    esp_timer_dump(f);
    (void)fclose(f);
    if (buf != NULL) {
        ESP_LOGI(TAG, "===== esp_timer 清单 =====\n%s===== end =====", buf);
        free(buf);
    }
}

void pm_ctl_idle_hits(uint32_t *core0, uint32_t *core1)
{
    if (core0 != NULL) {
        *core0 = s_idle_hits[0];
    }
    if (core1 != NULL) {
        *core1 = s_idle_hits[1];
    }
}

/* ==========================================================================
 * 活动窗口
 *
 * 不建定时器、不加锁：只存一个"截止时刻"（微秒）。读它的人（LVGL 任务、
 * 网页接口）用 esp_timer_get_time() 比较即可 —— 无唤醒、无临界区。
 * ========================================================================== */
static portMUX_TYPE      s_act_mux = portMUX_INITIALIZER_UNLOCKED;
static int64_t           s_active_until_us;
static uint32_t          s_active_count;
static uint32_t          s_active_ms_sum;

void pm_ctl_activity_ping(uint32_t ms)
{
    if (ms == 0) {
        ms = 1000;
    }
    const int64_t now = esp_timer_get_time();
    const int64_t until = now + (int64_t)ms * 1000;
    portENTER_CRITICAL(&s_act_mux);
    if (until > s_active_until_us) {
        s_active_until_us = until;
    }
    s_active_count++;
    s_active_ms_sum += ms;
    portEXIT_CRITICAL(&s_act_mux);
}

bool pm_ctl_is_active(void)
{
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_act_mux);
    const int64_t until = s_active_until_us;
    portEXIT_CRITICAL(&s_act_mux);
    return now < until;
}

void pm_ctl_activity_stats(uint32_t *count, uint32_t *total_ms)
{
    portENTER_CRITICAL(&s_act_mux);
    const uint32_t c = s_active_count;
    const uint32_t m = s_active_ms_sum;
    portEXIT_CRITICAL(&s_act_mux);
    if (count != NULL) {
        *count = c;
    }
    if (total_ms != NULL) {
        *total_ms = m;
    }
}

/* ==========================================================================
 * 手动拉高主频（测试用）
 * ========================================================================== */
static volatile bool s_stress_running;

typedef struct {
    int  ms;
    bool busy;
} stress_arg_t;

static void stress_task(void *arg)
{
    stress_arg_t a = *(stress_arg_t *)arg;
    free(arg);

#if CONFIG_PM_ENABLE
    esp_pm_lock_handle_t lock = NULL;
    if (esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "stress", &lock) == ESP_OK && lock != NULL) {
        (void)esp_pm_lock_acquire(lock);
    }
#endif

    ESP_LOGW(TAG, "压力测试开始: %d ms core=%d busy=%d（此时应看到 240MHz）",
             a.ms, xPortGetCoreID(), a.busy ? 1 : 0);

    const int64_t t0 = esp_timer_get_time();
    int64_t next_yield = t0 + 1000000LL;
    volatile uint32_t acc = 0;
    while ((esp_timer_get_time() - t0) < (int64_t)a.ms * 1000) {
        if (a.busy) {
            /* 满载：用一段确定的整数运算，volatile 保证不被优化掉；
             * 每秒主动让出 1 tick，避免优先级 5 持续饿死 IDLE0/IDLE1 触发 TWDT 复位。 */
            for (uint32_t i = 0; i < 20000; i++) {
                acc = acc * 1103515245u + 12345u;
            }
            const int64_t now = esp_timer_get_time();
            if (now >= next_yield) {
                vTaskDelay(1);
                next_yield = now + 1000000LL;
            }
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));    /* 只持锁，不干活 */
        }
    }

#if CONFIG_PM_ENABLE
    if (lock != NULL) {
        (void)esp_pm_lock_release(lock);
        esp_pm_lock_delete(lock);
    }
#endif
    (void)acc;
    ESP_LOGW(TAG, "压力测试结束（主频回到当前策略：插电 240 / 电池 80 MHz）");
    s_stress_running = false;
    vTaskDelete(NULL);
}

esp_err_t pm_ctl_stress_start(int ms, int core, bool busy)
{
    portENTER_CRITICAL(&s_act_mux);
    if (s_stress_running) {
        portEXIT_CRITICAL(&s_act_mux);
        return ESP_ERR_INVALID_STATE;
    }
    s_stress_running = true;
    portEXIT_CRITICAL(&s_act_mux);
    if (ms < 100) {
        ms = 100;
    }
    if (ms > 30000) {
        ms = 30000;
    }
    if (core != 0 && core != 1) {
        core = 1;               /* 默认核 1：不打扰核 0 的 WiFi */
    }

    stress_arg_t *arg = (stress_arg_t *)malloc(sizeof(*arg));
    if (arg == NULL) {
        portENTER_CRITICAL(&s_act_mux);
        s_stress_running = false;
        portEXIT_CRITICAL(&s_act_mux);
        return ESP_ERR_NO_MEM;
    }
    arg->ms = ms;
    arg->busy = busy;

    if (xTaskCreatePinnedToCore(stress_task, "pmstress", 3072, arg, 5, NULL, core) != pdPASS) {
        portENTER_CRITICAL(&s_act_mux);
        s_stress_running = false;
        portEXIT_CRITICAL(&s_act_mux);
        free(arg);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

bool pm_ctl_stress_running(void)
{
    return s_stress_running;
}

/* ==========================================================================
 * 省电模式（电池供电）
 *
 * ★ 注意：ESP-IDF 的 DFS 是"按锁"的 —— 只要有任务在跑，内核自己持
 *   CPU_FREQ_MAX 把频率顶到上限。所以"空闲降到 80"在 DFS 下做不到，
 *   唯一彻底的办法是把上限也压到 80（等于关掉 DFS），这里就是这么做的。
 * ========================================================================== */
static volatile bool s_power_save;
static volatile bool s_light_sleep;

void pm_ctl_set_power_save(bool save)
{
    if (s_power_save == save) {
        return;
    }
    s_power_save = save;
    /* 手动省电只调整 Wi-Fi 与界面刷新，CPU 始终固定 240 MHz。 */
    ESP_LOGW(TAG, "手动省电模式 → %s（CPU 固定 %d MHz）", save ? "开启" : "关闭",
             CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
}

void pm_ctl_set_light_sleep(bool on)
{
    /* ★ 实测：Wi-Fi 连着的时候打开 light-sleep，设备会在十几秒内失联
     *   （HTTP 超时，只能串口硬复位）。所以这里硬性拒绝，避免把设备锁死。 */
    if (on && net_is_connected()) {
        return;
    }
    /* 状态没变就别重配 —— 这个函数由 1Hz 心跳调用，每秒重配 PM 既刷日志又浪费。 */
    if (s_light_sleep == on) {
        return;
    }
#if CONFIG_PM_ENABLE
    const int fixed_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    esp_pm_config_t cfg = {
        .max_freq_mhz = fixed_mhz,
        .min_freq_mhz = fixed_mhz,
        .light_sleep_enable = on,
    };
    const esp_err_t err = esp_pm_configure(&cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "light-sleep 切换失败: %s", esp_err_to_name(err));
        return;
    }
#endif
    s_light_sleep = on;
    ESP_LOGW(TAG, "light-sleep %s（上限 %d MHz）", on ? "开" : "关",
             CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ);
}

void pm_ctl_light_sleep_force(bool on)
{
    /* 跳过 net_is_connected() 保护，直接设置（测试用）。 */
    if (s_light_sleep == on) {
        return;
    }
#if CONFIG_PM_ENABLE
    const int fixed_mhz = CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
    esp_pm_config_t cfg = {
        .max_freq_mhz = fixed_mhz,
        .min_freq_mhz = fixed_mhz,
        .light_sleep_enable = on,
    };
    const esp_err_t err = esp_pm_configure(&cfg);
    if (err == ESP_OK) {
        s_light_sleep = on;
    }
    ESP_LOGW(TAG, "【强制】light-sleep %s（固定 %dMHz）: %s", on ? "开" : "关",
             fixed_mhz, esp_err_to_name(err));
#else
    (void)on;
#endif
}

bool pm_ctl_light_sleep(void)
{
    return s_light_sleep;
}

bool pm_ctl_power_save(void)
{
    return s_power_save;
}

bool pm_ctl_enabled(void)
{
    return s_enabled;
}

int pm_ctl_min_mhz(void)
{
#if CONFIG_PM_ENABLE
    return s_enabled ? PM_MIN_MHZ : CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
#else
    return CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ;
#endif
}

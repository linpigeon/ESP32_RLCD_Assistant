/**
 * @file proactive_alert.c
 * @brief 主动语音简报（早安/晚间）与本地异常告警引擎。
 *
 * 设计要点：
 *   1. 去重与防刷屏：
 *      - 早安/晚间简报仅在设定时间后 15 分钟窗口内自动触发一次，按本地自然日去重；
 *      - 气象预警按 (type|color|title) 指纹去重，开机已有预警在免打扰时段静默记账不扰民；
 *      - 宿舍电费告警带 6 小时冷却（余额再降 >=3 度可提前复报），充值恢复后自动复位；
 *      - 设备低电量告警带迟滞（<=阈值触发，充电或回升 +10% 才复位）与 2 小时冷却；
 *      - 室内温湿度异常需持续 >=3 分钟才触发，冷却 4 小时。
 *   2. 栈安全与 Flash Cache 安全：
 *      - 大结构体（app_snapshot_t / sched_day_t / utodo_snapshot_t）一律走 PSRAM 动态分配；
 *      - NVS 写入若从 PSRAM 栈触发，转交内部 DRAM 一次性短任务提交，防止 Cache 禁用崩溃。
 */

#include "proactive_alert.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "app_state.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "scheduler.h"
#include "utodo_client.h"
#include "voice_engine.h"

static const char *TAG = "proactive";

#define NVS_NS                  "proactive"
#define BRIEF_WINDOW_MIN        15
#define BRIEF_POPUP_TTL_MS      18000U
#define ALERT_POPUP_TTL_MS      14000U

#define ELEC_COOLDOWN_MS        (6LL * 3600LL * 1000LL)
#define BATT_COOLDOWN_MS        (2LL * 3600LL * 1000LL)
#define INDOOR_SUSTAIN_MS       (3LL * 60LL * 1000LL)
#define INDOOR_COOLDOWN_MS      (4LL * 3600LL * 1000LL)

static SemaphoreHandle_t s_mux;
static bool s_inited;
static proactive_config_t s_cfg;
static proactive_status_t s_st;

/* 周期防重与迟滞状态（RAM） */
static int s_morning_ymd;
static int s_evening_ymd;
static int s_alert_day_ymd;

static bool s_wx_seeded;
static char s_last_wx_fp[128];

static bool    s_elec_alerted;
static float   s_elec_last_bal = 9999.0f;
static int64_t s_elec_last_ms;

static bool    s_batt_alerted;
static int64_t s_batt_last_ms;

static int64_t s_indoor_bad_since_ms;
static int64_t s_indoor_last_ms;
static int64_t s_last_tick_ms;

static void set_defaults(proactive_config_t *c)
{
    memset(c, 0, sizeof(*c));
    c->morning_enabled = true;
    c->morning_hour    = 8;
    c->morning_min     = 0;
    c->evening_enabled = true;
    c->evening_hour    = 22;
    c->evening_min     = 0;
    c->alert_weather   = true;
    c->alert_elec      = true;
    c->elec_low_kwh    = 15;
    c->alert_battery   = true;
    c->battery_low_pct = 15;
    c->alert_indoor    = false;
    c->tts_enabled     = true;
    c->dnd_start_hour  = 23;
    c->dnd_end_hour    = 8;
}

static void clamp_config(proactive_config_t *c)
{
    if (c->morning_hour > 23) c->morning_hour = 8;
    if (c->morning_min > 59)  c->morning_min = 0;
    if (c->evening_hour > 23) c->evening_hour = 22;
    if (c->evening_min > 59)  c->evening_min = 0;
    if (c->elec_low_kwh > 200) c->elec_low_kwh = 200;
    if (c->battery_low_pct < 5)  c->battery_low_pct = 5;
    if (c->battery_low_pct > 50) c->battery_low_pct = 50;
    if (c->dnd_start_hour > 23)  c->dnd_start_hour = 23;
    if (c->dnd_end_hour > 23)    c->dnd_end_hour = 8;
}

static void load_nvs(proactive_config_t *c)
{
    set_defaults(c);
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t v = 0;
    if (nvs_get_u8(h, "m_en", &v) == ESP_OK)     c->morning_enabled = (v != 0);
    if (nvs_get_u8(h, "m_hr", &v) == ESP_OK)     c->morning_hour = v;
    if (nvs_get_u8(h, "m_mn", &v) == ESP_OK)     c->morning_min = v;
    if (nvs_get_u8(h, "e_en", &v) == ESP_OK)     c->evening_enabled = (v != 0);
    if (nvs_get_u8(h, "e_hr", &v) == ESP_OK)     c->evening_hour = v;
    if (nvs_get_u8(h, "e_mn", &v) == ESP_OK)     c->evening_min = v;
    if (nvs_get_u8(h, "a_wx", &v) == ESP_OK)     c->alert_weather = (v != 0);
    if (nvs_get_u8(h, "a_el", &v) == ESP_OK)     c->alert_elec = (v != 0);
    uint16_t v16 = 0;
    if (nvs_get_u16(h, "el_kwh", &v16) == ESP_OK) c->elec_low_kwh = v16;
    if (nvs_get_u8(h, "a_bt", &v) == ESP_OK)     c->alert_battery = (v != 0);
    if (nvs_get_u8(h, "bt_pct", &v) == ESP_OK)   c->battery_low_pct = v;
    if (nvs_get_u8(h, "a_in", &v) == ESP_OK)     c->alert_indoor = (v != 0);
    if (nvs_get_u8(h, "tts", &v) == ESP_OK)      c->tts_enabled = (v != 0);
    if (nvs_get_u8(h, "dnd_s", &v) == ESP_OK)    c->dnd_start_hour = v;
    if (nvs_get_u8(h, "dnd_e", &v) == ESP_OK)    c->dnd_end_hour = v;
    nvs_close(h);
    clamp_config(c);
}

static esp_err_t save_nvs_direct(const proactive_config_t *c)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    (void)nvs_set_u8(h, "m_en",   c->morning_enabled ? 1 : 0);
    (void)nvs_set_u8(h, "m_hr",   c->morning_hour);
    (void)nvs_set_u8(h, "m_mn",   c->morning_min);
    (void)nvs_set_u8(h, "e_en",   c->evening_enabled ? 1 : 0);
    (void)nvs_set_u8(h, "e_hr",   c->evening_hour);
    (void)nvs_set_u8(h, "e_mn",   c->evening_min);
    (void)nvs_set_u8(h, "a_wx",   c->alert_weather ? 1 : 0);
    (void)nvs_set_u8(h, "a_el",   c->alert_elec ? 1 : 0);
    (void)nvs_set_u16(h, "el_kwh", c->elec_low_kwh);
    (void)nvs_set_u8(h, "a_bt",   c->alert_battery ? 1 : 0);
    (void)nvs_set_u8(h, "bt_pct", c->battery_low_pct);
    (void)nvs_set_u8(h, "a_in",   c->alert_indoor ? 1 : 0);
    (void)nvs_set_u8(h, "tts",    c->tts_enabled ? 1 : 0);
    (void)nvs_set_u8(h, "dnd_s",  c->dnd_start_hour);
    (void)nvs_set_u8(h, "dnd_e",  c->dnd_end_hour);
    err = nvs_commit(h);
    nvs_close(h);
    return err;
}

typedef struct {
    proactive_config_t cfg;
    SemaphoreHandle_t  done;
    esp_err_t          err;
} nvs_save_req_t;

static void nvs_save_dram_task(void *arg)
{
    nvs_save_req_t *req = (nvs_save_req_t *)arg;
    req->err = save_nvs_direct(&req->cfg);
    xSemaphoreGive(req->done);
    vTaskDelete(NULL);
}

static bool is_in_dnd(const proactive_config_t *cfg, int hour)
{
    if (cfg == NULL || cfg->dnd_start_hour == cfg->dnd_end_hour) {
        return false;
    }
    const int h = hour % 24;
    if (cfg->dnd_start_hour < cfg->dnd_end_hour) {
        return h >= (int)cfg->dnd_start_hour && h < (int)cfg->dnd_end_hour;
    }
    return h >= (int)cfg->dnd_start_hour || h < (int)cfg->dnd_end_hour;
}

static bool get_local_now(struct tm *out_tm, time_t *out_sec)
{
    const time_t now = time(NULL);
    if (now < 1700000000LL) {
        return false;
    }
    if (out_sec != NULL) {
        *out_sec = now;
    }
    memset(out_tm, 0, sizeof(*out_tm));
    localtime_r(&now, out_tm);
    return true;
}

static int tm_to_ymd(const struct tm *lt)
{
    return (lt->tm_year + 1900) * 10000 + (lt->tm_mon + 1) * 100 + lt->tm_mday;
}

static const char *wday_cn(int tm_wday)
{
    static const char *const kWd[7] = {
        "星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"
    };
    return kWd[(tm_wday >= 0 && tm_wday < 7) ? tm_wday : 0];
}

static const char *color_cn(const char *color)
{
    if (color == NULL) return "";
    if (strcmp(color, "red") == 0)    return "红色";
    if (strcmp(color, "orange") == 0) return "橙色";
    if (strcmp(color, "yellow") == 0) return "黄色";
    if (strcmp(color, "blue") == 0)   return "蓝色";
    return "";
}

static bool is_severe_wx_alert(const weather_alert_t *a)
{
    if (a == NULL) return false;
    return strcmp(a->color, "red") == 0 || strcmp(a->color, "orange") == 0 ||
           strcmp(a->severity, "extreme") == 0 || strcmp(a->severity, "severe") == 0;
}

static void strip_course_marks(char *dst, size_t cap, const char *src)
{
    (void)strlcpy(dst, src ? src : "", cap);
    static const char *const kMarks[] = {
        "\xE2\x98\x85", "\xE2\x98\x86", "\xE2\x96\xB2", "\xE2\x96\xA0",
        "\xE2\x97\x8F", "\xE2\x97\x86", "\xE2\x97\x8B", "\xE2\x96\xB3",
    };
    bool changed = true;
    while (changed) {
        changed = false;
        size_t n = strlen(dst);
        while (n > 0 && (dst[n - 1] == ' ' || dst[n - 1] == '\t')) {
            dst[--n] = '\0';
            changed = true;
        }
        for (size_t i = 0; i < sizeof(kMarks) / sizeof(kMarks[0]); i++) {
            const size_t ml = strlen(kMarks[i]);
            if (n >= ml && memcmp(dst + n - ml, kMarks[i], ml) == 0) {
                dst[n - ml] = '\0';
                changed = true;
                break;
            }
        }
    }
}

static void append_fmt(char *buf, size_t cap, size_t *pos, const char *fmt, ...)
{
    if (*pos + 1 >= cap) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf + *pos, cap - *pos, fmt, ap);
    va_end(ap);
    if (n > 0) {
        *pos += ((size_t)n < cap - *pos) ? (size_t)n : (cap - *pos - 1);
    }
}

static void compose_brief_text(proactive_brief_kind_t kind, const struct tm *lt,
                               char *out, size_t cap)
{
    out[0] = '\0';
    size_t pos = 0;

    app_snapshot_t *snap = heap_caps_calloc(1, sizeof(app_snapshot_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    sched_day_t *day = heap_caps_calloc(1, sizeof(sched_day_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    utodo_snapshot_t *utodo = heap_caps_calloc(1, sizeof(utodo_snapshot_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (snap == NULL || day == NULL || utodo == NULL) {
        heap_caps_free(snap);
        heap_caps_free(day);
        heap_caps_free(utodo);
        (void)strlcpy(out, kind == PROACTIVE_BRIEF_EVENING ? "晚上好，请注意休息。" : "早上好，祝你今天顺利。", cap);
        return;
    }

    app_state_snapshot(snap);
    utodo_client_get_snapshot(utodo);

    char iso[16] = { 0 };
    if (kind == PROACTIVE_BRIEF_EVENING) {
        struct tm tmr = *lt;
        tmr.tm_hour = 12;
        tmr.tm_mday += 1;
        mktime(&tmr);
        snprintf(iso, sizeof(iso), "%04u-%02u-%02u",
                 (unsigned)(tmr.tm_year + 1900) % 10000u,
                 (unsigned)(tmr.tm_mon + 1) % 100u,
                 (unsigned)tmr.tm_mday % 100u);
        (void)scheduler_get_day(iso, day);

        append_fmt(out, cap, &pos, "晚上好，明天是%d月%d日%s。",
                   tmr.tm_mon + 1, tmr.tm_mday, wday_cn(tmr.tm_wday));

        if (snap->weather.day_count >= 2) {
            const weather_day_t *wd = &snap->weather.days[1];
            append_fmt(out, cap, &pos, "明天%s，%d到%d度。",
                       wd->text_day[0] ? wd->text_day : "天气正常",
                       (int)wd->temp_min, (int)wd->temp_max);
        }

        if (day->count > 0) {
            char cname[SCHED_TITLE_LEN + 4];
            strip_course_marks(cname, sizeof(cname), day->items[0].title);
            if (day->items[0].location[0]) {
                append_fmt(out, cap, &pos, "明天有%d项日程，首项%s %s（%s）。",
                           (int)day->count,
                           day->items[0].start[0] ? day->items[0].start : "全天",
                           cname, day->items[0].location);
            } else {
                append_fmt(out, cap, &pos, "明天有%d项日程，首项%s %s。",
                           (int)day->count,
                           day->items[0].start[0] ? day->items[0].start : "全天",
                           cname);
            }
        } else {
            append_fmt(out, cap, &pos, "明天暂无日程安排。");
        }

        if (utodo->valid && utodo->total_pending > 0) {
            if (utodo->overdue_count > 0) {
                append_fmt(out, cap, &pos, "云端还有%u项待办，其中%u项已逾期。",
                           (unsigned)utodo->total_pending, (unsigned)utodo->overdue_count);
            } else {
                append_fmt(out, cap, &pos, "云端还有%u项待办未完成。",
                           (unsigned)utodo->total_pending);
            }
        }
    } else {
        snprintf(iso, sizeof(iso), "%04u-%02u-%02u",
                 (unsigned)(lt->tm_year + 1900) % 10000u,
                 (unsigned)(lt->tm_mon + 1) % 100u,
                 (unsigned)lt->tm_mday % 100u);
        (void)scheduler_get_day(iso, day);

        append_fmt(out, cap, &pos, "早上好，今天是%d月%d日%s。",
                   lt->tm_mon + 1, lt->tm_mday, wday_cn(lt->tm_wday));

        if (snap->weather.now.valid) {
            append_fmt(out, cap, &pos, "当前%s%d度",
                       snap->weather.now.text[0] ? snap->weather.now.text : "",
                       (int)snap->weather.now.temp);
            if (snap->weather.day_count >= 1) {
                append_fmt(out, cap, &pos, "，今日%d到%d度。",
                           (int)snap->weather.days[0].temp_min,
                           (int)snap->weather.days[0].temp_max);
            } else {
                append_fmt(out, cap, &pos, "。");
            }
        }

        if (snap->weather.alert_count > 0 && snap->weather.alerts[0].active) {
            const weather_alert_t *a = &snap->weather.alerts[0];
            if (a->type[0]) {
                append_fmt(out, cap, &pos, "注意%s%s预警。", a->type, color_cn(a->color));
            } else if (a->title[0]) {
                append_fmt(out, cap, &pos, "注意%s。", a->title);
            }
        }

        if (day->count > 0) {
            char cname[SCHED_TITLE_LEN + 4];
            strip_course_marks(cname, sizeof(cname), day->items[0].title);
            if (day->items[0].location[0]) {
                append_fmt(out, cap, &pos, "今日%d项日程，首项%s %s（%s）。",
                           (int)day->count,
                           day->items[0].start[0] ? day->items[0].start : "全天",
                           cname, day->items[0].location);
            } else {
                append_fmt(out, cap, &pos, "今日%d项日程，首项%s %s。",
                           (int)day->count,
                           day->items[0].start[0] ? day->items[0].start : "全天",
                           cname);
            }
        } else {
            append_fmt(out, cap, &pos, "今日暂无课表日程。");
        }

        if (utodo->valid && utodo->total_pending > 0) {
            if (utodo->overdue_count > 0 || utodo->due_today_count > 0) {
                append_fmt(out, cap, &pos, "云端%u项待办，逾期%u项、今日截止%u项。",
                           (unsigned)utodo->total_pending,
                           (unsigned)utodo->overdue_count,
                           (unsigned)utodo->due_today_count);
            } else {
                append_fmt(out, cap, &pos, "云端共有%u项待办，今日无紧急截止。",
                           (unsigned)utodo->total_pending);
            }
        }

        if (snap->elec.valid && snap->elec.balance <= (float)proactive_alert_get_elec_low_kwh()) {
            append_fmt(out, cap, &pos, "宿舍电费仅剩%.1f度，记得充值。", (double)snap->elec.balance);
        }
    }

    heap_caps_free(snap);
    heap_caps_free(day);
    heap_caps_free(utodo);
}

static void dispatch_alert(const char *popup_title, const char *popup_body,
                           const char *speech_text, bool allow_tts, bool is_brief,
                           uint32_t ttl_ms, time_t now_sec)
{
    utodo_client_show_alert(popup_title, popup_body, ttl_ms);
    if (allow_tts && speech_text != NULL && speech_text[0] != '\0') {
        (void)voice_engine_speak_async(speech_text);
    }

    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (is_brief) {
            s_st.last_brief_at = (int64_t)now_sec;
            (void)strlcpy(s_st.last_brief_text, popup_body ? popup_body : "",
                          sizeof(s_st.last_brief_text));
        } else {
            s_st.last_alert_at = (int64_t)now_sec;
            s_st.alerts_today++;
            (void)strlcpy(s_st.last_alert_text, popup_body ? popup_body : "",
                          sizeof(s_st.last_alert_text));
        }
        xSemaphoreGive(s_mux);
    }
    ESP_LOGI(TAG, "%s: %s (tts=%d)", popup_title, popup_body ? popup_body : "", (int)allow_tts);
}

esp_err_t proactive_alert_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }
    s_mux = xSemaphoreCreateMutex();
    if (s_mux == NULL) {
        return ESP_ERR_NO_MEM;
    }
    memset(&s_st, 0, sizeof(s_st));
    load_nvs(&s_cfg);
    s_inited = true;
    ESP_LOGI(TAG, "主动简报与告警已初始化: 早安=%s(%02u:%02u) 晚间=%s(%02u:%02u) 告警[天气=%d 电费=%d(<=%u度) 电量=%d(<=%u%%) 室内=%d] 免打扰=%02u-%02u",
             s_cfg.morning_enabled ? "开" : "关", (unsigned)s_cfg.morning_hour, (unsigned)s_cfg.morning_min,
             s_cfg.evening_enabled ? "开" : "关", (unsigned)s_cfg.evening_hour, (unsigned)s_cfg.evening_min,
             (int)s_cfg.alert_weather, (int)s_cfg.alert_elec, (unsigned)s_cfg.elec_low_kwh,
             (int)s_cfg.alert_battery, (unsigned)s_cfg.battery_low_pct, (int)s_cfg.alert_indoor,
             (unsigned)s_cfg.dnd_start_hour, (unsigned)s_cfg.dnd_end_hour);
    return ESP_OK;
}

void proactive_alert_get_config(proactive_config_t *out)
{
    if (out == NULL) {
        return;
    }
    if (!s_inited) {
        set_defaults(out);
        return;
    }
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(100)) == pdTRUE) {
        *out = s_cfg;
        xSemaphoreGive(s_mux);
    }
}

uint16_t proactive_alert_get_elec_low_kwh(void)
{
    uint16_t v = 15;
    if (!s_inited) {
        return v;
    }
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(100)) == pdTRUE) {
        v = s_cfg.elec_low_kwh;
        xSemaphoreGive(s_mux);
    }
    return v;
}

esp_err_t proactive_alert_save_config(const proactive_config_t *cfg)
{
    if (!s_inited || cfg == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    proactive_config_t next = *cfg;
    clamp_config(&next);

    /* 通过内部 DRAM 一次性短任务安全写 NVS，兼容任意 PSRAM/DRAM 调用栈 */
    nvs_save_req_t *req = heap_caps_calloc(1, sizeof(nvs_save_req_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (req == NULL) {
        return ESP_ERR_NO_MEM;
    }
    req->cfg = next;
    req->done = xSemaphoreCreateBinary();
    req->err = ESP_FAIL;
    if (req->done == NULL) {
        heap_caps_free(req);
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = ESP_ERR_NO_MEM;
    if (xTaskCreate(nvs_save_dram_task, "pro_nvs", 3072, req, 5, NULL) == pdPASS) {
        if (xSemaphoreTake(req->done, pdMS_TO_TICKS(3000)) == pdTRUE) {
            err = req->err;
        } else {
            err = ESP_ERR_TIMEOUT;
        }
    }
    vSemaphoreDelete(req->done);
    heap_caps_free(req);
    if (err != ESP_OK) {
        return err;
    }

    bool elec_cfg_changed = false;
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(100)) == pdTRUE) {
        elec_cfg_changed = (s_cfg.elec_low_kwh != next.elec_low_kwh) ||
                           (s_cfg.alert_elec != next.alert_elec);
        s_cfg = next;
        xSemaphoreGive(s_mux);
    }
    if (elec_cfg_changed) {
        s_elec_alerted = false;
        s_elec_last_ms = 0;
        app_state_elec_refresh_low((float)next.elec_low_kwh);
    }
    ESP_LOGI(TAG, "主动简报与告警配置已保存: 早安=%02u:%02u(%d) 晚间=%02u:%02u(%d) 电费<=%u度(%d) 免打扰=%02u-%02u",
             (unsigned)next.morning_hour, (unsigned)next.morning_min, (int)next.morning_enabled,
             (unsigned)next.evening_hour, (unsigned)next.evening_min, (int)next.evening_enabled,
             (unsigned)next.elec_low_kwh, (int)next.alert_elec,
             (unsigned)next.dnd_start_hour, (unsigned)next.dnd_end_hour);
    return ESP_OK;
}

void proactive_alert_get_status(proactive_status_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!s_inited) {
        return;
    }
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(100)) == pdTRUE) {
        *out = s_st;
        xSemaphoreGive(s_mux);
    }
}

esp_err_t proactive_alert_trigger_brief(proactive_brief_kind_t kind, bool ignore_dnd,
                                        char *out_text, size_t out_cap)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    proactive_config_t cfg;
    proactive_alert_get_config(&cfg);

    struct tm lt;
    time_t now_sec = 0;
    if (!get_local_now(&lt, &now_sec)) {
        return ESP_ERR_INVALID_STATE;
    }

    proactive_brief_kind_t resolved = kind;
    if (resolved == PROACTIVE_BRIEF_AUTO) {
        resolved = (lt.tm_hour >= 18) ? PROACTIVE_BRIEF_EVENING : PROACTIVE_BRIEF_MORNING;
    }

    char *text = heap_caps_calloc(1, PROACTIVE_TEXT_LEN, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (text == NULL) {
        return ESP_ERR_NO_MEM;
    }
    compose_brief_text(resolved, &lt, text, PROACTIVE_TEXT_LEN);

    const bool dnd = !ignore_dnd && is_in_dnd(&cfg, lt.tm_hour);
    const char *title = (resolved == PROACTIVE_BRIEF_EVENING) ? "晚间简报" : "早安简报";
    dispatch_alert(title, text, text, cfg.tts_enabled && !dnd, true, BRIEF_POPUP_TTL_MS, now_sec);

    if (out_text != NULL && out_cap > 0) {
        (void)strlcpy(out_text, text, out_cap);
    }
    heap_caps_free(text);
    return ESP_OK;
}

esp_err_t proactive_alert_trigger_test_alert(char *out_text, size_t out_cap)
{
    if (!s_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    proactive_config_t cfg;
    proactive_alert_get_config(&cfg);

    struct tm lt;
    time_t now_sec = 0;
    (void)get_local_now(&lt, &now_sec);

    const char *msg = "异常告警测试：气象、电费与低电量主动监控通道工作正常。";
    dispatch_alert("异常告警", msg, msg, cfg.tts_enabled, false, ALERT_POPUP_TTL_MS, now_sec);
    if (out_text != NULL && out_cap > 0) {
        (void)strlcpy(out_text, msg, out_cap);
    }
    return ESP_OK;
}

void proactive_alert_tick(void)
{
    if (!s_inited) {
        return;
    }
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    if (s_last_tick_ms > 0 && (now_ms - s_last_tick_ms) < 5000LL) {
        return;
    }
    s_last_tick_ms = now_ms;

    struct tm lt;
    time_t now_sec = 0;
    if (!get_local_now(&lt, &now_sec)) {
        return;
    }

    const int ymd = tm_to_ymd(&lt);
    if (ymd != s_alert_day_ymd) {
        s_alert_day_ymd = ymd;
        if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(50)) == pdTRUE) {
            s_st.alerts_today = 0;
            s_st.morning_done_today = (s_morning_ymd == ymd);
            s_st.evening_done_today = (s_evening_ymd == ymd);
            xSemaphoreGive(s_mux);
        }
    }

    proactive_config_t cfg;
    proactive_alert_get_config(&cfg);
    const bool dnd = is_in_dnd(&cfg, lt.tm_hour);
    const int cur_min = lt.tm_hour * 60 + lt.tm_min;

    /* 1. 定时早安简报（设定时间后 15 分钟内自动触发一次） */
    if (cfg.morning_enabled && s_morning_ymd != ymd) {
        const int target = (int)cfg.morning_hour * 60 + (int)cfg.morning_min;
        if (cur_min >= target && cur_min < target + BRIEF_WINDOW_MIN) {
            s_morning_ymd = ymd;
            if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(50)) == pdTRUE) {
                s_st.morning_done_today = true;
                xSemaphoreGive(s_mux);
            }
            (void)proactive_alert_trigger_brief(PROACTIVE_BRIEF_MORNING, false, NULL, 0);
            return;
        }
    }

    /* 2. 定时晚间明日预告 */
    if (cfg.evening_enabled && s_evening_ymd != ymd) {
        const int target = (int)cfg.evening_hour * 60 + (int)cfg.evening_min;
        if (cur_min >= target && cur_min < target + BRIEF_WINDOW_MIN) {
            s_evening_ymd = ymd;
            if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(50)) == pdTRUE) {
                s_st.evening_done_today = true;
                xSemaphoreGive(s_mux);
            }
            (void)proactive_alert_trigger_brief(PROACTIVE_BRIEF_EVENING, false, NULL, 0);
            return;
        }
    }

    /* 3. 异常状态巡检（快照放 PSRAM 避免压栈） */
    app_snapshot_t *snap = heap_caps_calloc(1, sizeof(app_snapshot_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (snap == NULL) {
        return;
    }
    app_state_snapshot(snap);

    /* 3a. 气象预警新增/升级 */
    if (snap->weather.updated_at > 0) {
        char fp[128] = { 0 };
        if (snap->weather.alert_count > 0 && snap->weather.alerts[0].active) {
            const weather_alert_t *a = &snap->weather.alerts[0];
            snprintf(fp, sizeof(fp), "%s|%s|%s", a->type, a->color, a->title);
        }
        if (!s_wx_seeded) {
            s_wx_seeded = true;
            (void)strlcpy(s_last_wx_fp, fp, sizeof(s_last_wx_fp));
        } else if (fp[0] != '\0' && strcmp(fp, s_last_wx_fp) != 0) {
            (void)strlcpy(s_last_wx_fp, fp, sizeof(s_last_wx_fp));
            if (cfg.alert_weather) {
                const weather_alert_t *a = &snap->weather.alerts[0];
                char body[160];
                if (a->type[0]) {
                    snprintf(body, sizeof(body), "气象预警：%s%s预警，请注意防范。",
                             a->type, color_cn(a->color));
                } else {
                    snprintf(body, sizeof(body), "气象预警：%s，请注意防范。", a->title);
                }
                /* 橙/红高级别灾害预警可穿透夜间免打扰 */
                const bool tts = cfg.tts_enabled && (!dnd || is_severe_wx_alert(a));
                dispatch_alert("异常告警", body, body, tts, false, ALERT_POPUP_TTL_MS, now_sec);
                heap_caps_free(snap);
                return;
            }
        } else if (fp[0] == '\0') {
            s_last_wx_fp[0] = '\0';
        }
    }

    /* 3b. 宿舍电费低余额告警（统一以用户配置的本地阈值为准，忽略上游 40 度误报，6h 冷却防刷屏） */
    if (snap->elec.valid) {
        const float thresh = (float)cfg.elec_low_kwh;
        const bool is_low = (snap->elec.balance <= thresh);
        if (!is_low) {
            /* 真正充值回升（高于阈值 +5 度且比上次告警高 >=5 度）才立即复位冷却 */
            if (snap->elec.balance >= thresh + 5.0f && snap->elec.balance >= s_elec_last_bal + 5.0f) {
                s_elec_alerted = false;
                s_elec_last_ms = 0;
            }
            if (!s_elec_alerted) {
                s_elec_last_bal = snap->elec.balance;
            }
        } else if (cfg.alert_elec) {
            const bool cooled = (s_elec_last_ms == 0) || ((now_ms - s_elec_last_ms) >= ELEC_COOLDOWN_MS);
            const bool dropped = (snap->elec.balance <= s_elec_last_bal - 3.0f);
            if (cooled && (!s_elec_alerted || dropped || snap->elec.balance <= 5.0f)) {
                s_elec_alerted = true;
                s_elec_last_bal = snap->elec.balance;
                s_elec_last_ms = now_ms;
                char body[128];
                snprintf(body, sizeof(body), "宿舍电费仅剩 %.1f 度，请及时充值。",
                         (double)snap->elec.balance);
                dispatch_alert("异常告警", body, body, cfg.tts_enabled && !dnd,
                               false, ALERT_POPUP_TTL_MS, now_sec);
                heap_caps_free(snap);
                return;
            }
        }
    }

    /* 3c. 设备低电量告警（未充电且 <= 阈值，充电或回升 +10% 复位，2h 冷却） */
    if (snap->power.valid) {
        if (snap->power.charging || snap->power.percent >= (uint8_t)(cfg.battery_low_pct + 10)) {
            s_batt_alerted = false;
        } else if (cfg.alert_battery && !snap->power.charging &&
                   snap->power.percent <= cfg.battery_low_pct) {
            const bool cooled = (s_batt_last_ms == 0) || ((now_ms - s_batt_last_ms) >= BATT_COOLDOWN_MS);
            if (!s_batt_alerted && cooled) {
                s_batt_alerted = true;
                s_batt_last_ms = now_ms;
                char body[128];
                snprintf(body, sizeof(body), "设备电量仅剩 %u%%，请及时充电。",
                         (unsigned)snap->power.percent);
                dispatch_alert("异常告警", body, body, cfg.tts_enabled && !dnd,
                               false, ALERT_POPUP_TTL_MS, now_sec);
                heap_caps_free(snap);
                return;
            }
        }
    }

    /* 3d. 室内温湿度异常告警（持续 >=3 分钟，4h 冷却） */
    if (cfg.alert_indoor && snap->indoor.valid) {
        const float t = snap->indoor.temp_c;
        const float h = snap->indoor.humidity;
        const bool bad = (t >= 34.0f || t <= 6.0f || h >= 85.0f || h <= 20.0f);
        if (!bad) {
            s_indoor_bad_since_ms = 0;
        } else {
            if (s_indoor_bad_since_ms == 0) {
                s_indoor_bad_since_ms = now_ms;
            }
            const bool sustained = (now_ms - s_indoor_bad_since_ms) >= INDOOR_SUSTAIN_MS;
            const bool cooled = (s_indoor_last_ms == 0) || ((now_ms - s_indoor_last_ms) >= INDOOR_COOLDOWN_MS);
            if (sustained && cooled) {
                s_indoor_last_ms = now_ms;
                char body[128];
                snprintf(body, sizeof(body), "室内环境异常：当前 %.1f℃，湿度 %.0f%%，注意通风调节。",
                         (double)t, (double)h);
                dispatch_alert("异常告警", body, body, cfg.tts_enabled && !dnd,
                               false, ALERT_POPUP_TTL_MS, now_sec);
                heap_caps_free(snap);
                return;
            }
        }
    } else {
        s_indoor_bad_since_ms = 0;
    }

    heap_caps_free(snap);
}

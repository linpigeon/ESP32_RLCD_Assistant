#include "utodo_client.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "app_state.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "net_services.h"
#include "nvs.h"
#include "pm_ctl.h"
#include "power_model.h"
#include "scheduler.h"
#include "voice_engine.h"

#define UTODO_NVS_NS          "utodo_cfg"
#define UTODO_BODY_MAX        (16 * 1024)
#define UTODO_SCHED_BODY_MAX  (36 * 1024)
#define UTODO_HTTP_MS         12000
#define UTODO_SSE_STACK_BYTES 14336
#define UTODO_SSE_LINE_MAX    2048
#define UTODO_ALERT_TTL_MS    10000

static const char *TAG = "utodo";

static SemaphoreHandle_t s_mux;
static utodo_config_t s_cfg;
static utodo_snapshot_t *s_snap; /* 放在 PSRAM，避免占用内部 DRAM */
static bool s_inited = false;
static volatile bool s_refresh_req = true;
static volatile bool s_sse_online = false;
static volatile bool s_sse_reconnect = false;
static volatile bool s_nvs_saving = false;
static int64_t s_next_sync_ms = 0;
static int64_t s_last_notif_seq = 0;
static int32_t s_last_sched_rev = -1;

/* 云推送提醒弹窗与最近 5 条历史缓存（PSRAM，由 s_mux 保护） */
static char           s_alert_title[UTODO_ALERT_TITLE_LEN];
static char           s_alert_body[UTODO_ALERT_BODY_LEN];
static int64_t        s_alert_until_ms = 0;
static utodo_notif_t *s_notif_hist;
static size_t         s_notif_hist_cnt = 0;

static void utodo_sse_task(void *arg);
static void utodo_catchup_missed_notifications(void);

/* 弱符号：通知 UI 右栏刷新（ui 组件链接后自动覆盖） */
void __attribute__((weak)) ui_schedule_mark_dirty(void) {}

static void set_err(char *out, size_t cap, const char *msg)
{
    if (out != NULL && cap > 0) {
        (void)strlcpy(out, msg ? msg : "", cap);
    }
}

static void trim_trailing_slash(char *s)
{
    if (s == NULL) {
        return;
    }
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '/' || s[n - 1] == ' ' || s[n - 1] == '\r' || s[n - 1] == '\n')) {
        s[--n] = '\0';
    }
}

bool utodo_client_url_valid(const char *url)
{
    if (url == NULL || url[0] == '\0') {
        return false;
    }
    const bool ok_scheme = (strncmp(url, "https://", 8) == 0 && url[8] != '\0') ||
                           (strncmp(url, "http://", 7) == 0 && url[7] != '\0');
    if (!ok_scheme) {
        return false;
    }
    for (const char *p = url; *p != '\0'; p++) {
        if ((unsigned char)*p <= 0x20 || *p == '"' || *p == '\'' || *p == '\\') {
            return false;
        }
    }
    return strlen(url) < UTODO_URL_LEN;
}

static void make_default_device_id(char *out, size_t cap)
{
    uint8_t mac[6] = { 0 };
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) == ESP_OK) {
        snprintf(out, cap, "esp32-rlcd-%02x%02x%02x", mac[3], mac[4], mac[5]);
    } else {
        (void)strlcpy(out, "esp32-rlcd-01", cap);
    }
}

static void config_defaults(utodo_config_t *out)
{
    memset(out, 0, sizeof(*out));
    out->enabled = false;
    out->interval_min = 5;
    out->push_tts_enabled = true;
    out->schedule_sync_enabled = true;
    out->dnd_start_hour = 23;
    out->dnd_end_hour = 8;
    make_default_device_id(out->device_id, sizeof(out->device_id));
}

static void nvs_get_str_opt(nvs_handle_t h, const char *key, char *dst, size_t cap)
{
    size_t len = cap;
    if (nvs_get_str(h, key, dst, &len) != ESP_OK) {
        dst[0] = '\0';
    }
}

static void load_config_nvs(utodo_config_t *out)
{
    config_defaults(out);
    nvs_handle_t h = 0;
    if (nvs_open(UTODO_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t en = 0;
    if (nvs_get_u8(h, "enabled", &en) == ESP_OK) {
        out->enabled = (en != 0);
    }
    uint16_t iv = 5;
    if (nvs_get_u16(h, "interval", &iv) == ESP_OK && iv >= 1 && iv <= 120) {
        out->interval_min = iv;
    }
    uint8_t pt = 1;
    if (nvs_get_u8(h, "push_tts", &pt) == ESP_OK) {
        out->push_tts_enabled = (pt != 0);
    }
    uint8_t ss = 1;
    if (nvs_get_u8(h, "sched_sync", &ss) == ESP_OK) {
        out->schedule_sync_enabled = (ss != 0);
    }
    uint8_t ds = 23, de = 8;
    if (nvs_get_u8(h, "dnd_s", &ds) == ESP_OK && ds <= 23) {
        out->dnd_start_hour = ds;
    }
    if (nvs_get_u8(h, "dnd_e", &de) == ESP_OK && de <= 23) {
        out->dnd_end_hour = de;
    }
    int64_t lseq = 0;
    if (nvs_get_i64(h, "last_seq", &lseq) == ESP_OK && lseq > 0) {
        s_last_notif_seq = lseq;
    }
    nvs_get_str_opt(h, "url", out->server_url, sizeof(out->server_url));
    nvs_get_str_opt(h, "token", out->token, sizeof(out->token));
    char dev[UTODO_DEVID_LEN] = { 0 };
    nvs_get_str_opt(h, "devid", dev, sizeof(dev));
    if (dev[0] != '\0') {
        (void)strlcpy(out->device_id, dev, sizeof(out->device_id));
    }
    nvs_close(h);
    trim_trailing_slash(out->server_url);
}

static esp_err_t save_config_nvs(const utodo_config_t *cfg)
{
    nvs_handle_t h = 0;
    esp_err_t err = nvs_open(UTODO_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(h, "enabled", cfg->enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u16(h, "interval", cfg->interval_min);
    if (err == ESP_OK) err = nvs_set_u8(h, "push_tts", cfg->push_tts_enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u8(h, "sched_sync", cfg->schedule_sync_enabled ? 1 : 0);
    if (err == ESP_OK) err = nvs_set_u8(h, "dnd_s", cfg->dnd_start_hour % 24u);
    if (err == ESP_OK) err = nvs_set_u8(h, "dnd_e", cfg->dnd_end_hour % 24u);
    if (err == ESP_OK) err = nvs_set_str(h, "url", cfg->server_url);
    if (err == ESP_OK) err = nvs_set_str(h, "token", cfg->token);
    if (err == ESP_OK) err = nvs_set_str(h, "devid", cfg->device_id);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

/* ★ IDF 6.1 规定写 NVS/Flash 时当前任务栈必须位于内部 DRAM，
 *   utodo_sse 使用 PSRAM 栈，因此游标落盘交由一次性内部 DRAM 短任务完成。 */
static void nvs_seq_saver_task(void *arg)
{
    (void)arg;
    for (;;) {
        int64_t seq = 0;
        if (s_mux != NULL && xSemaphoreTake(s_mux, pdMS_TO_TICKS(200)) == pdTRUE) {
            seq = s_last_notif_seq;
            xSemaphoreGive(s_mux);
        }
        if (seq > 0) {
            nvs_handle_t h = 0;
            if (nvs_open(UTODO_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
                if (nvs_set_i64(h, "last_seq", seq) == ESP_OK) {
                    (void)nvs_commit(h);
                }
                nvs_close(h);
            }
        }
        int64_t cur = 0;
        if (s_mux != NULL && xSemaphoreTake(s_mux, pdMS_TO_TICKS(200)) == pdTRUE) {
            cur = s_last_notif_seq;
            if (cur <= seq) {
                s_nvs_saving = false;
                xSemaphoreGive(s_mux);
                break;
            }
            xSemaphoreGive(s_mux);
        } else {
            s_nvs_saving = false;
            break;
        }
    }
    vTaskDelete(NULL);
}

static void save_last_notif_seq_nvs(int64_t seq)
{
    if (seq <= 0) {
        return;
    }
    bool need_spawn = false;
    if (s_mux != NULL && xSemaphoreTake(s_mux, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (!s_nvs_saving) {
            s_nvs_saving = true;
            need_spawn = true;
        }
        xSemaphoreGive(s_mux);
    }
    if (need_spawn) {
        if (xTaskCreate(nvs_seq_saver_task, "ut_nvs", 3072, NULL, 2, NULL) != pdPASS) {
            s_nvs_saving = false;
        }
    }
}

esp_err_t utodo_client_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }
    s_mux = xSemaphoreCreateMutex();
    s_snap = heap_caps_calloc(1, sizeof(utodo_snapshot_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_snap == NULL) {
        s_snap = calloc(1, sizeof(utodo_snapshot_t));
    }
    s_notif_hist = heap_caps_calloc(UTODO_NOTIF_HISTORY_MAX, sizeof(utodo_notif_t),
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_mux == NULL || s_snap == NULL) {
        return ESP_ERR_NO_MEM;
    }
    load_config_nvs(&s_cfg);
    s_snap->configured = s_cfg.enabled && utodo_client_url_valid(s_cfg.server_url) &&
                         s_cfg.token[0] != '\0';
    s_inited = true;
    s_refresh_req = true;
    s_sse_reconnect = false;

    TaskHandle_t sse_h = NULL;
    if (xTaskCreatePinnedToCoreWithCaps(utodo_sse_task, "utodo_sse", UTODO_SSE_STACK_BYTES,
                                        NULL, 2, &sse_h, 0,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS) {
        power_model_note_stack("utodo_sse", UTODO_SSE_STACK_BYTES);
    } else {
        ESP_LOGW(TAG, "创建 utodo_sse 任务失败，将仅使用定时轮询");
    }

    ESP_LOGI(TAG, "UniversityToDo 云客户端就绪 (enabled=%d configured=%d dev=%s)",
             (int)s_cfg.enabled, (int)s_snap->configured, s_cfg.device_id);
    return ESP_OK;
}

void utodo_client_get_config(utodo_config_t *out)
{
    if (out == NULL) {
        return;
    }
    if (!s_inited) {
        config_defaults(out);
        return;
    }
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(500)) == pdTRUE) {
        *out = s_cfg;
        xSemaphoreGive(s_mux);
    }
}

esp_err_t utodo_client_save_config(const utodo_config_t *cfg)
{
    if (!s_inited || cfg == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    utodo_config_t next = *cfg;
    trim_trailing_slash(next.server_url);
    if (next.interval_min < 1) next.interval_min = 1;
    if (next.interval_min > 120) next.interval_min = 120;
    if (next.device_id[0] == '\0') {
        make_default_device_id(next.device_id, sizeof(next.device_id));
    }
    if (next.server_url[0] != '\0' && !utodo_client_url_valid(next.server_url)) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = save_config_nvs(&next);
    if (err != ESP_OK) {
        return err;
    }
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(500)) == pdTRUE) {
        s_cfg = next;
        s_snap->configured = s_cfg.enabled && utodo_client_url_valid(s_cfg.server_url) &&
                             s_cfg.token[0] != '\0';
        if (!s_snap->configured) {
            s_snap->valid = false;
            s_snap->count = 0;
            s_snap->total_pending = 0;
            s_snap->overdue_count = 0;
            s_snap->due_today_count = 0;
            s_snap->due_3d_count = 0;
            s_snap->last_err[0] = '\0';
        }
        s_snap->version++;
        xSemaphoreGive(s_mux);
    }
    s_refresh_req = true;
    s_sse_reconnect = true;
    s_next_sync_ms = 0;
    ui_schedule_mark_dirty();
    return ESP_OK;
}

void utodo_client_request_refresh(void)
{
    s_refresh_req = true;
}

void utodo_client_get_snapshot(utodo_snapshot_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!s_inited || s_snap == NULL) {
        return;
    }
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(200)) == pdTRUE) {
        *out = *s_snap;
        out->sse_online = s_sse_online;
        xSemaphoreGive(s_mux);
    }
}

void utodo_client_get_brief(utodo_status_brief_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (!s_inited || s_snap == NULL) {
        return;
    }
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(50)) == pdTRUE) {
        out->configured = s_snap->configured;
        out->valid = s_snap->valid;
        out->sse_online = s_sse_online;
        out->has_error = (s_snap->last_err[0] != '\0');
        xSemaphoreGive(s_mux);
    }
}

bool utodo_client_get_alert(char *title_out, size_t title_cap,
                            char *body_out, size_t body_cap,
                            int *rem_sec_out)
{
    if (!s_inited || s_mux == NULL) {
        return false;
    }
    bool active = false;
    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (s_alert_until_ms > now_ms && s_alert_title[0] != '\0') {
            active = true;
            if (title_out != NULL && title_cap > 0) {
                (void)strlcpy(title_out, s_alert_title, title_cap);
            }
            if (body_out != NULL && body_cap > 0) {
                (void)strlcpy(body_out, s_alert_body, body_cap);
            }
            if (rem_sec_out != NULL) {
                const int64_t rem = (s_alert_until_ms - now_ms + 999LL) / 1000LL;
                *rem_sec_out = (rem < 1) ? 1 : ((rem > 99) ? 99 : (int)rem);
            }
        }
        xSemaphoreGive(s_mux);
    }
    return active;
}

void utodo_client_dismiss_alert(void)
{
    if (!s_inited || s_mux == NULL) {
        return;
    }
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_alert_until_ms = 0;
        s_alert_title[0] = '\0';
        s_alert_body[0] = '\0';
        xSemaphoreGive(s_mux);
    }
}

static void set_sse_online(bool online)
{
    if (s_sse_online == online) {
        return;
    }
    s_sse_online = online;
    if (s_mux != NULL && s_snap != NULL && xSemaphoreTake(s_mux, pdMS_TO_TICKS(200)) == pdTRUE) {
        s_snap->sse_online = online;
        s_snap->version++;
        xSemaphoreGive(s_mux);
    }
    ui_schedule_mark_dirty();
}

void utodo_client_show_alert(const char *title, const char *body, uint32_t ttl_ms)
{
    if (!s_inited || s_mux == NULL || title == NULL || title[0] == '\0') {
        return;
    }
    const uint32_t dur = (ttl_ms >= 3000U && ttl_ms <= 60000U) ? ttl_ms : UTODO_ALERT_TTL_MS;
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(200)) == pdTRUE) {
        (void)strlcpy(s_alert_title, title, sizeof(s_alert_title));
        (void)strlcpy(s_alert_body, body ? body : "", sizeof(s_alert_body));
        s_alert_until_ms = esp_timer_get_time() / 1000LL + (int64_t)dur;
        xSemaphoreGive(s_mux);
    }
    pm_ctl_activity_ping(dur + 1500U);
}

static void set_push_alert(const char *title, const char *body)
{
    utodo_client_show_alert(title, body, UTODO_ALERT_TTL_MS);
}

static bool is_in_dnd_window(const utodo_config_t *cfg)
{
    if (cfg == NULL || cfg->dnd_start_hour == cfg->dnd_end_hour) {
        return false;
    }
    const time_t now_sec = time(NULL);
    if (now_sec < 1700000000LL) {
        return false;
    }
    struct tm lt;
    memset(&lt, 0, sizeof(lt));
    localtime_r(&now_sec, &lt);
    const uint8_t h = (uint8_t)(lt.tm_hour % 24);
    if (cfg->dnd_start_hour < cfg->dnd_end_hour) {
        return h >= cfg->dnd_start_hour && h < cfg->dnd_end_hour;
    }
    return h >= cfg->dnd_start_hour || h < cfg->dnd_end_hour;
}

static void record_notif_history(const char *kind, const char *title, const char *body, int64_t ts_sec)
{
    if (!s_inited || s_mux == NULL || s_notif_hist == NULL || title == NULL || title[0] == '\0') {
        return;
    }
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(200)) == pdTRUE) {
        const size_t keep = (s_notif_hist_cnt < UTODO_NOTIF_HISTORY_MAX)
                                ? s_notif_hist_cnt
                                : (UTODO_NOTIF_HISTORY_MAX - 1);
        if (keep > 0) {
            memmove(&s_notif_hist[1], &s_notif_hist[0], keep * sizeof(utodo_notif_t));
        }
        memset(&s_notif_hist[0], 0, sizeof(utodo_notif_t));
        (void)strlcpy(s_notif_hist[0].kind, (kind && kind[0]) ? kind : "notice", sizeof(s_notif_hist[0].kind));
        (void)strlcpy(s_notif_hist[0].title, title, sizeof(s_notif_hist[0].title));
        (void)strlcpy(s_notif_hist[0].body, body ? body : "", sizeof(s_notif_hist[0].body));
        s_notif_hist[0].received_at = (ts_sec > 1700000000LL) ? ts_sec : (int64_t)time(NULL);
        if (s_notif_hist_cnt < UTODO_NOTIF_HISTORY_MAX) {
            s_notif_hist_cnt++;
        }
        xSemaphoreGive(s_mux);
    }
}

size_t utodo_client_get_history(utodo_notif_t *out, size_t max_items)
{
    if (!s_inited || s_mux == NULL || s_notif_hist == NULL || out == NULL || max_items == 0) {
        return 0;
    }
    size_t n = 0;
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(150)) == pdTRUE) {
        n = (s_notif_hist_cnt < max_items) ? s_notif_hist_cnt : max_items;
        if (n > 0) {
            memcpy(out, s_notif_hist, n * sizeof(utodo_notif_t));
        }
        xSemaphoreGive(s_mux);
    }
    return n;
}

static void maybe_speak_push(const char *title, const char *body, int extra_count)
{
    utodo_config_t cfg;
    utodo_client_get_config(&cfg);
    if (!cfg.push_tts_enabled) {
        return;
    }
    if (is_in_dnd_window(&cfg)) {
        ESP_LOGI(TAG, "当前处于免打扰时段 (%02u:00-%02u:00)，云推送仅静默弹窗",
                 (unsigned)cfg.dnd_start_hour, (unsigned)cfg.dnd_end_hour);
        return;
    }
    char spoken[240];
    if (extra_count > 0) {
        snprintf(spoken, sizeof(spoken), "收到 %d 条云端提醒，最新一条：%s。%s",
                 extra_count + 1, title ? title : "", body ? body : "");
    } else if (body != NULL && body[0] != '\0') {
        snprintf(spoken, sizeof(spoken), "%s。%s", title ? title : "", body);
    } else {
        snprintf(spoken, sizeof(spoken), "%s", title ? title : "");
    }
    (void)voice_engine_speak_async(spoken);
}

void utodo_client_trigger_test_push(const char *title, const char *body)
{
    const char *t = (title != NULL && title[0] != '\0') ? title : "云推送测试";
    const char *b = (body != NULL && body[0] != '\0') ? body : "弹窗提醒与语音播报联调正常";
    record_notif_history("test", t, b, (int64_t)time(NULL));
    set_push_alert(t, b);
    maybe_speak_push(t, b, 0);
}

static void advance_notif_seq(int64_t seq)
{
    if (seq <= 0) {
        return;
    }
    bool changed = false;
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(150)) == pdTRUE) {
        if (seq > s_last_notif_seq) {
            s_last_notif_seq = seq;
            changed = true;
        }
        xSemaphoreGive(s_mux);
    }
    if (changed) {
        save_last_notif_seq_nvs(seq);
    }
}

static void handle_sse_event(const char *ev_name, const char *data_json)
{
    if (ev_name == NULL || ev_name[0] == '\0' || data_json == NULL || data_json[0] == '\0') {
        return;
    }
    if (strcmp(ev_name, "connected") == 0) {
        cJSON *root = cJSON_Parse(data_json);
        int32_t srv_rev = -1;
        if (root != NULL) {
            const cJSON *jr = cJSON_GetObjectItemCaseSensitive(root, "serverRev");
            if (cJSON_IsNumber(jr)) {
                srv_rev = (int32_t)jr->valuedouble;
            }
            cJSON_Delete(root);
        }
        bool need_sync = true;
        if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(200)) == pdTRUE) {
            need_sync = (!s_snap->valid) || (srv_rev >= 0 && srv_rev != s_snap->server_rev);
            xSemaphoreGive(s_mux);
        }
        ESP_LOGI(TAG, "SSE 已连接 (serverRev=%ld need_sync=%d)", (long)srv_rev, (int)need_sync);
        if (need_sync) {
            (void)utodo_client_sync_now(NULL, 0);
        }
        utodo_catchup_missed_notifications();
        return;
    }

    if (strcmp(ev_name, "sync_update") == 0) {
        ESP_LOGI(TAG, "SSE 收到 sync_update，立即同步云端待办");
        (void)utodo_client_sync_now(NULL, 0);
        return;
    }

    if (strcmp(ev_name, "notification") == 0) {
        cJSON *root = cJSON_Parse(data_json);
        if (root != NULL) {
            const cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "items");
            if (cJSON_IsArray(items)) {
                const int n = cJSON_GetArraySize(items);
                int64_t max_seq = 0;
                const char *show_title = "云端新提醒";
                const char *show_body = "";
                for (int i = 0; i < n; i++) {
                    const cJSON *el = cJSON_GetArrayItem(items, i);
                    if (!cJSON_IsObject(el)) continue;
                    const cJSON *jseq = cJSON_GetObjectItemCaseSensitive(el, "seq");
                    if (cJSON_IsNumber(jseq) && (int64_t)jseq->valuedouble > max_seq) {
                        max_seq = (int64_t)jseq->valuedouble;
                    }
                    const cJSON *jk = cJSON_GetObjectItemCaseSensitive(el, "kind");
                    const cJSON *jt = cJSON_GetObjectItemCaseSensitive(el, "title");
                    const cJSON *jb = cJSON_GetObjectItemCaseSensitive(el, "body");
                    const char *k = cJSON_IsString(jk) ? jk->valuestring : "notice";
                    const char *t = (cJSON_IsString(jt) && jt->valuestring[0]) ? jt->valuestring : "云端新提醒";
                    const char *b = (cJSON_IsString(jb) && jb->valuestring[0]) ? jb->valuestring : "";
                    record_notif_history(k, t, b, (int64_t)time(NULL));
                    if (i == n - 1) {
                        show_title = t;
                        show_body = b;
                    }
                }
                if (max_seq > 0) {
                    advance_notif_seq(max_seq);
                }
                if (n > 0) {
                    char title_buf[UTODO_ALERT_TITLE_LEN];
                    if (n > 1) {
                        snprintf(title_buf, sizeof(title_buf), "%s (+%d)", show_title, n - 1);
                    } else {
                        (void)strlcpy(title_buf, show_title, sizeof(title_buf));
                    }
                    ESP_LOGI(TAG, "SSE 收到云推送 (%d 条): %s | %s", n, title_buf, show_body);
                    set_push_alert(title_buf, show_body);
                    maybe_speak_push(show_title, show_body, n - 1);
                }
            }
            cJSON_Delete(root);
        }
        (void)utodo_client_sync_now(NULL, 0);
    }
}

static void utodo_sse_task(void *arg)
{
    (void)arg;
    char *line = heap_caps_malloc(UTODO_SSE_LINE_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *data = heap_caps_malloc(UTODO_SSE_LINE_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (line == NULL || data == NULL) {
        heap_caps_free(line);
        heap_caps_free(data);
        ESP_LOGE(TAG, "utodo_sse 缓冲分配失败");
        vTaskDelete(NULL);
        return;
    }

    int backoff_s = 2;
    for (;;) {
        utodo_config_t cfg;
        utodo_client_get_config(&cfg);

        const bool ready = cfg.enabled &&
                           utodo_client_url_valid(cfg.server_url) &&
                           cfg.token[0] != '\0' &&
                           net_is_connected() &&
                           !pm_ctl_power_save();
        if (!ready) {
            set_sse_online(false);
            backoff_s = 2;
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        s_sse_reconnect = false;
        char url[UTODO_URL_LEN + UTODO_DEVID_LEN + 32];
        snprintf(url, sizeof(url), "%s/v1/events?deviceId=%s", cfg.server_url, cfg.device_id);

        esp_http_client_config_t hcfg = {
            .url = url,
            .method = HTTP_METHOD_GET,
            .timeout_ms = 4000,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .keep_alive_enable = true,
            .buffer_size = 1024,
            .buffer_size_tx = 512,
            .disable_auto_redirect = true,
        };
        esp_http_client_handle_t cli = esp_http_client_init(&hcfg);
        if (cli == NULL) {
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        char auth[UTODO_TOKEN_LEN + 16];
        snprintf(auth, sizeof(auth), "Bearer %s", cfg.token);
        esp_http_client_set_header(cli, "Authorization", auth);
        esp_http_client_set_header(cli, "Accept", "text/event-stream");
        esp_http_client_set_header(cli, "Cache-Control", "no-cache");
        esp_http_client_set_header(cli, "X-Device-Id", cfg.device_id);

        esp_err_t err = esp_http_client_open(cli, 0);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "SSE 连接失败: %s（%ds 后重试）", esp_err_to_name(err), backoff_s);
            esp_http_client_cleanup(cli);
            set_sse_online(false);
            vTaskDelay(pdMS_TO_TICKS(backoff_s * 1000));
            backoff_s = (backoff_s < 30) ? (backoff_s * 2) : 30;
            continue;
        }

        (void)esp_http_client_fetch_headers(cli);
        const int status = esp_http_client_get_status_code(cli);
        if (status != 200) {
            ESP_LOGW(TAG, "SSE 握手返回 HTTP %d", status);
            esp_http_client_close(cli);
            esp_http_client_cleanup(cli);
            set_sse_online(false);
            const int wait_s = (status == 401 || status == 403) ? 60 : backoff_s;
            vTaskDelay(pdMS_TO_TICKS(wait_s * 1000));
            backoff_s = (backoff_s < 30) ? (backoff_s * 2) : 30;
            continue;
        }

        set_sse_online(true);
        backoff_s = 2;

        char ev_name[32] = { 0 };
        size_t line_len = 0;
        size_t data_len = 0;
        data[0] = '\0';
        int64_t last_rx_ms = esp_timer_get_time() / 1000LL;

        for (;;) {
            if (s_sse_reconnect || !net_is_connected() || pm_ctl_power_save()) {
                break;
            }
            char ch = 0;
            const int r = esp_http_client_read(cli, &ch, 1);
            if (r == 1) {
                last_rx_ms = esp_timer_get_time() / 1000LL;
                if (ch == '\r') {
                    continue;
                }
                if (ch == '\n') {
                    line[line_len] = '\0';
                    if (line_len == 0) {
                        if (ev_name[0] != '\0' && data_len > 0) {
                            handle_sse_event(ev_name, data);
                        }
                        ev_name[0] = '\0';
                        data_len = 0;
                        data[0] = '\0';
                    } else if (strncmp(line, "event:", 6) == 0) {
                        const char *p = line + 6;
                        while (*p == ' ') p++;
                        (void)strlcpy(ev_name, p, sizeof(ev_name));
                    } else if (strncmp(line, "data:", 5) == 0) {
                        const char *p = line + 5;
                        while (*p == ' ') p++;
                        const size_t plen = strlen(p);
                        if (data_len + plen + 2 < UTODO_SSE_LINE_MAX) {
                            if (data_len > 0) {
                                data[data_len++] = '\n';
                            }
                            memcpy(data + data_len, p, plen);
                            data_len += plen;
                            data[data_len] = '\0';
                        }
                    }
                    line_len = 0;
                } else if (line_len + 1 < UTODO_SSE_LINE_MAX) {
                    line[line_len++] = ch;
                }
                continue;
            }
            if (r == -ESP_ERR_HTTP_EAGAIN) {
                if (esp_timer_get_time() / 1000LL - last_rx_ms > 75000LL) {
                    ESP_LOGW(TAG, "SSE 心跳超时（>75s 无数据），主动重连");
                    break;
                }
                continue;
            }
            ESP_LOGW(TAG, "SSE 连接断开 (r=%d)，准备重连", r);
            break;
        }

        esp_http_client_close(cli);
        esp_http_client_cleanup(cli);
        set_sse_online(false);
        if (!s_sse_reconnect) {
            vTaskDelay(pdMS_TO_TICKS(backoff_s * 1000));
            backoff_s = (backoff_s < 30) ? (backoff_s * 2) : 30;
        }
    }
}

/* --------------------------------------------------------------------------
 * HTTP 收发辅助（统一走 PSRAM 缓冲 + 根证书束）
 * -------------------------------------------------------------------------- */
typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
    bool   overflow;
} http_buf_t;

static esp_err_t http_ev_cb(esp_http_client_event_t *evt)
{
    http_buf_t *b = (http_buf_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA && b != NULL && evt->data_len > 0) {
        if (b->len + (size_t)evt->data_len + 1 > b->cap) {
            b->overflow = true;
            return ESP_FAIL;
        }
        memcpy(b->buf + b->len, evt->data, (size_t)evt->data_len);
        b->len += (size_t)evt->data_len;
        b->buf[b->len] = '\0';
    }
    return ESP_OK;
}

static esp_err_t do_http_json_cap(esp_http_client_method_t method,
                                  const char *full_url,
                                  const char *bearer_token,
                                  const char *device_id,
                                  const char *req_body,
                                  size_t resp_cap,
                                  int *out_status,
                                  char **out_body)
{
    *out_status = 0;
    *out_body = NULL;

    char *resp = heap_caps_malloc(resp_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (resp == NULL) {
        return ESP_ERR_NO_MEM;
    }
    resp[0] = '\0';
    http_buf_t hb = { .buf = resp, .len = 0, .cap = resp_cap, .overflow = false };

    esp_http_client_config_t hc = {
        .url = full_url,
        .method = method,
        .timeout_ms = UTODO_HTTP_MS,
        .event_handler = http_ev_cb,
        .user_data = &hb,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
    };
    if (strncmp(full_url, "https://", 8) == 0) {
        hc.crt_bundle_attach = esp_crt_bundle_attach;
    }

    esp_http_client_handle_t cli = esp_http_client_init(&hc);
    if (cli == NULL) {
        heap_caps_free(resp);
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_set_header(cli, "Accept", "application/json");
    esp_http_client_set_header(cli, "User-Agent", "ESP32-RLCD-Assistant/1.1");
    if (bearer_token != NULL && bearer_token[0] != '\0') {
        char auth[UTODO_TOKEN_LEN + 16];
        snprintf(auth, sizeof(auth), "Bearer %s", bearer_token);
        esp_http_client_set_header(cli, "Authorization", auth);
    }
    if (device_id != NULL && device_id[0] != '\0') {
        esp_http_client_set_header(cli, "X-Device-Id", device_id);
    }
    if (req_body != NULL) {
        esp_http_client_set_header(cli, "Content-Type", "application/json; charset=utf-8");
        esp_http_client_set_post_field(cli, req_body, (int)strlen(req_body));
    }

    esp_err_t err = esp_http_client_perform(cli);
    const int st = esp_http_client_get_status_code(cli);
    if (err == ESP_OK || st >= 400) {
        *out_status = st;
        if (st >= 400) {
            err = ESP_OK;
        }
    }
    esp_http_client_cleanup(cli);

    if (err != ESP_OK || hb.overflow) {
        heap_caps_free(resp);
        return hb.overflow ? ESP_ERR_NO_MEM : err;
    }
    *out_body = resp;
    return ESP_OK;
}

static esp_err_t do_http_json(esp_http_client_method_t method,
                              const char *full_url,
                              const char *bearer_token,
                              const char *device_id,
                              const char *req_body,
                              int *out_status,
                              char **out_body)
{
    return do_http_json_cap(method, full_url, bearer_token, device_id, req_body,
                            UTODO_BODY_MAX, out_status, out_body);
}

typedef struct {
    sched_event_t    *items;
    size_t            count;
    SemaphoreHandle_t done_sem;
    esp_err_t         err;
    size_t            written;
} sched_apply_req_t;

/* ★ 内部 DRAM 短任务执行 scheduler_replace_all（NVS 写安全，避免 PSRAM 栈断言）。 */
static void sched_apply_dram_task(void *arg)
{
    sched_apply_req_t *req = (sched_apply_req_t *)arg;
    size_t bad_idx = (size_t)-1;
    req->err = scheduler_replace_all(req->items, req->count, &req->written, &bad_idx);
    if (req->err != ESP_OK) {
        ESP_LOGW(TAG, "云端课表写入 NVS 失败: %s (bad_idx=%u)",
                 esp_err_to_name(req->err), (unsigned)bad_idx);
    }
    xSemaphoreGive(req->done_sem);
    vTaskDelete(NULL);
}

static void utf8_copy_safe(char *dst, size_t cap, const char *src)
{
    if (dst == NULL || cap == 0) return;
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    while (src[i] != '\0') {
        const unsigned char c = (unsigned char)src[i];
        size_t n = 1;
        if ((c & 0xE0) == 0xC0) n = 2;
        else if ((c & 0xF0) == 0xE0) n = 3;
        else if ((c & 0xF8) == 0xF0) n = 4;
        if (i + n >= cap) break;
        for (size_t k = 0; k < n; k++) dst[i + k] = src[i + k];
        i += n;
    }
    dst[i] = '\0';
}

esp_err_t utodo_client_sync_schedule_now(char *err_out, size_t err_cap)
{
    if (!s_inited) {
        set_err(err_out, err_cap, "模块未初始化");
        return ESP_ERR_INVALID_STATE;
    }
    utodo_config_t cfg;
    utodo_client_get_config(&cfg);
    if (!cfg.enabled || !utodo_client_url_valid(cfg.server_url) || cfg.token[0] == '\0') {
        set_err(err_out, err_cap, "未配置云同步地址或令牌");
        return ESP_ERR_INVALID_STATE;
    }

    char url[UTODO_URL_LEN + 48];
    snprintf(url, sizeof(url), "%s/v1/device-schedule?past=14&days=42&limit=180", cfg.server_url);

    int status = 0;
    char *body = NULL;
    esp_err_t err = do_http_json_cap(HTTP_METHOD_GET, url, cfg.token, cfg.device_id,
                                     NULL, UTODO_SCHED_BODY_MAX, &status, &body);
    if (err != ESP_OK) {
        set_err(err_out, err_cap, "拉取云端课表超时或失败");
        ESP_LOGW(TAG, "拉取 /v1/device-schedule 失败: %s", esp_err_to_name(err));
        return err;
    }
    if (status != 200 || body == NULL) {
        heap_caps_free(body);
        char msg[48];
        snprintf(msg, sizeof(msg), "云端课表 HTTP %d", status);
        set_err(err_out, err_cap, msg);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(body);
    heap_caps_free(body);
    if (root == NULL) {
        set_err(err_out, err_cap, "云端课表 JSON 解析失败");
        return ESP_FAIL;
    }

    const cJSON *jterm = cJSON_GetObjectItemCaseSensitive(root, "termStartDate");
    const char *term_start = (cJSON_IsString(jterm) && jterm->valuestring[0]) ? jterm->valuestring : "";
    const cJSON *jrev = cJSON_GetObjectItemCaseSensitive(root, "serverRev");
    const int32_t srv_rev = cJSON_IsNumber(jrev) ? (int32_t)jrev->valuedouble : 0;
    const cJSON *jitems = cJSON_GetObjectItemCaseSensitive(root, "items");

    sched_event_t *evs = heap_caps_calloc(SCHED_MAX_EVENTS, sizeof(sched_event_t),
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (evs == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }

    size_t count = 0;
    if (cJSON_IsArray(jitems)) {
        const cJSON *el = NULL;
        cJSON_ArrayForEach(el, jitems) {
            if (count >= SCHED_MAX_EVENTS) break;
            if (!cJSON_IsObject(el)) continue;
            const cJSON *jd = cJSON_GetObjectItemCaseSensitive(el, "date");
            const cJSON *js = cJSON_GetObjectItemCaseSensitive(el, "start");
            const cJSON *je = cJSON_GetObjectItemCaseSensitive(el, "end");
            const cJSON *jt = cJSON_GetObjectItemCaseSensitive(el, "title");
            const cJSON *jl = cJSON_GetObjectItemCaseSensitive(el, "location");
            if (!cJSON_IsString(jd) || !cJSON_IsString(jt) || jt->valuestring[0] == '\0') continue;

            sched_event_t *e = &evs[count++];
            e->id = 0;
            (void)strlcpy(e->date, jd->valuestring, sizeof(e->date));
            if (cJSON_IsString(js) && js->valuestring[0] != '\0') {
                (void)strlcpy(e->start, js->valuestring, sizeof(e->start));
                e->all_day = false;
            } else {
                e->all_day = true;
            }
            if (cJSON_IsString(je) && je->valuestring[0] != '\0') {
                (void)strlcpy(e->end, je->valuestring, sizeof(e->end));
            }
            utf8_copy_safe(e->title, sizeof(e->title), jt->valuestring);
            if (cJSON_IsString(jl) && jl->valuestring[0] != '\0') {
                utf8_copy_safe(e->location, sizeof(e->location), jl->valuestring);
            }
        }
    }
    cJSON_Delete(root);

    /* 若云端尚未配置课表（termStartDate 为空且 0 条），保留本地现有日程不清空 */
    if (count == 0 && term_start[0] == '\0') {
        heap_caps_free(evs);
        ESP_LOGI(TAG, "云端暂无课表数据，保留本地日程");
        set_err(err_out, err_cap, "");
        return ESP_OK;
    }

    sched_apply_req_t req = {
        .items = evs,
        .count = count,
        .done_sem = xSemaphoreCreateBinary(),
        .err = ESP_FAIL,
        .written = 0,
    };
    if (req.done_sem == NULL) {
        heap_caps_free(evs);
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(sched_apply_dram_task, "ut_sch", 4096, &req, 3, NULL) == pdPASS) {
        (void)xSemaphoreTake(req.done_sem, pdMS_TO_TICKS(15000));
    }
    vSemaphoreDelete(req.done_sem);
    heap_caps_free(evs);

    if (req.err != ESP_OK) {
        set_err(err_out, err_cap, "写入本地日程失败");
        return req.err;
    }

    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(300)) == pdTRUE) {
        s_snap->schedule_synced = true;
        s_snap->schedule_count = (uint16_t)req.written;
        s_last_sched_rev = srv_rev;
        s_snap->version++;
        xSemaphoreGive(s_mux);
    }
    ui_schedule_mark_dirty();
    ESP_LOGI(TAG, "云端课表同步完成: 写入 %u 条 (rev=%ld)", (unsigned)req.written, (long)srv_rev);
    set_err(err_out, err_cap, "");
    return ESP_OK;
}

/**
 * 断网重连 / 重启后的离线推送补拉：
 *   - 首次运行（s_last_notif_seq == 0）：仅拉取最新游标 latestSeq 落盘，避免重放陈旧历史；
 *   - 已有游标（s_last_notif_seq > 0）：拉取 since=s_last_notif_seq 期间错过的推送，
 *     全部写入最近 5 条语音回看历史，并弹一条汇总提醒卡片 + 按免打扰规则语音播报。
 */
static void utodo_catchup_missed_notifications(void)
{
    utodo_config_t cfg;
    utodo_client_get_config(&cfg);
    if (!cfg.enabled || !utodo_client_url_valid(cfg.server_url) || cfg.token[0] == '\0') {
        return;
    }

    int64_t since_seq = 0;
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(150)) == pdTRUE) {
        since_seq = s_last_notif_seq;
        xSemaphoreGive(s_mux);
    }

    char url[UTODO_URL_LEN + 64];
    if (since_seq <= 0) {
        snprintf(url, sizeof(url), "%s/v1/notifications?since=0&limit=1", cfg.server_url);
    } else {
        snprintf(url, sizeof(url), "%s/v1/notifications?since=%lld&limit=10",
                 cfg.server_url, (long long)since_seq);
    }

    int status = 0;
    char *body = NULL;
    if (do_http_json(HTTP_METHOD_GET, url, cfg.token, cfg.device_id, NULL, &status, &body) != ESP_OK) {
        return;
    }
    if (status != 200 || body == NULL) {
        heap_caps_free(body);
        return;
    }

    cJSON *root = cJSON_Parse(body);
    heap_caps_free(body);
    if (root == NULL) {
        return;
    }

    int64_t latest_seq = 0;
    const cJSON *jlat = cJSON_GetObjectItemCaseSensitive(root, "latestSeq");
    if (cJSON_IsNumber(jlat) && jlat->valuedouble > 0) {
        latest_seq = (int64_t)jlat->valuedouble;
    }

    if (since_seq <= 0) {
        if (latest_seq > 0) {
            advance_notif_seq(latest_seq);
            ESP_LOGI(TAG, "初始化离线推送游标 latestSeq=%lld", (long long)latest_seq);
        }
        cJSON_Delete(root);
        return;
    }

    const cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "items");
    if (cJSON_IsArray(items)) {
        const int n = cJSON_GetArraySize(items);
        const char *last_title = NULL;
        const char *last_body = "";
        int64_t max_seq = latest_seq;
        for (int i = 0; i < n; i++) {
            const cJSON *el = cJSON_GetArrayItem(items, i);
            if (!cJSON_IsObject(el)) continue;
            const cJSON *jseq = cJSON_GetObjectItemCaseSensitive(el, "seq");
            if (cJSON_IsNumber(jseq) && (int64_t)jseq->valuedouble > max_seq) {
                max_seq = (int64_t)jseq->valuedouble;
            }
            const cJSON *jk = cJSON_GetObjectItemCaseSensitive(el, "kind");
            const cJSON *jt = cJSON_GetObjectItemCaseSensitive(el, "title");
            const cJSON *jb = cJSON_GetObjectItemCaseSensitive(el, "body");
            const cJSON *jc = cJSON_GetObjectItemCaseSensitive(el, "createdAt");
            const char *k = cJSON_IsString(jk) ? jk->valuestring : "notice";
            const char *t = (cJSON_IsString(jt) && jt->valuestring[0]) ? jt->valuestring : "离线提醒";
            const char *b = (cJSON_IsString(jb) && jb->valuestring[0]) ? jb->valuestring : "";
            const int64_t ts_sec = (cJSON_IsNumber(jc) && jc->valuedouble > 1700000000000.0)
                                       ? (int64_t)(jc->valuedouble / 1000.0)
                                       : (int64_t)time(NULL);
            record_notif_history(k, t, b, ts_sec);
            last_title = t;
            last_body = b;
        }
        if (max_seq > since_seq) {
            advance_notif_seq(max_seq);
        }
        if (n > 0 && last_title != NULL) {
            char title_buf[UTODO_ALERT_TITLE_LEN];
            if (n > 1) {
                snprintf(title_buf, sizeof(title_buf), "离线推送 %s (+%d)", last_title, n - 1);
            } else {
                (void)strlcpy(title_buf, last_title, sizeof(title_buf));
            }
            ESP_LOGI(TAG, "断网补拉到 %d 条离线推送 (seq %lld->%lld): %s",
                     n, (long long)since_seq, (long long)max_seq, title_buf);
            set_push_alert(title_buf, last_body);
            maybe_speak_push(last_title, last_body, n - 1);
        }
    }
    cJSON_Delete(root);
}

static uint8_t parse_priority(const char *s)
{
    if (s == NULL) return 1;
    if (strcmp(s, "urgent") == 0) return 3;
    if (strcmp(s, "high") == 0) return 2;
    if (strcmp(s, "low") == 0) return 0;
    return 1;
}

static void record_sync_error(const char *msg)
{
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(300)) == pdTRUE) {
        (void)strlcpy(s_snap->last_err, msg ? msg : "同步失败", sizeof(s_snap->last_err));
        s_snap->version++;
        xSemaphoreGive(s_mux);
    }
}

esp_err_t utodo_client_sync_now(char *err_out, size_t err_cap)
{
    if (!s_inited) {
        set_err(err_out, err_cap, "模块未初始化");
        return ESP_ERR_INVALID_STATE;
    }
    utodo_config_t cfg;
    utodo_client_get_config(&cfg);
    if (!cfg.enabled || !utodo_client_url_valid(cfg.server_url) || cfg.token[0] == '\0') {
        set_err(err_out, err_cap, "未配置云同步地址或令牌");
        return ESP_ERR_INVALID_STATE;
    }

    char url[UTODO_URL_LEN + 32];
    snprintf(url, sizeof(url), "%s/v1/device-brief?limit=%d", cfg.server_url, UTODO_MAX_ITEMS);

    int status = 0;
    char *body = NULL;
    esp_err_t err = do_http_json(HTTP_METHOD_GET, url, cfg.token, cfg.device_id, NULL, &status, &body);
    if (err != ESP_OK) {
        const char *m = "连接云端超时或失败";
        record_sync_error(m);
        set_err(err_out, err_cap, m);
        ESP_LOGW(TAG, "拉取 /v1/device-brief 失败: %s", esp_err_to_name(err));
        return err;
    }

    if (status != 200) {
        char msg[64];
        if (status == 401) {
            (void)strlcpy(msg, "令牌失效，请重新配对", sizeof(msg));
        } else if (status == 404) {
            (void)strlcpy(msg, "服务端未升级 /v1/device-brief", sizeof(msg));
        } else {
            snprintf(msg, sizeof(msg), "云端 HTTP %d", status);
        }
        heap_caps_free(body);
        record_sync_error(msg);
        set_err(err_out, err_cap, msg);
        ESP_LOGW(TAG, "同步返回 HTTP %d", status);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(body);
    heap_caps_free(body);
    if (root == NULL) {
        record_sync_error("响应 JSON 解析失败");
        set_err(err_out, err_cap, "响应 JSON 解析失败");
        return ESP_FAIL;
    }

    utodo_snapshot_t *next = heap_caps_calloc(1, sizeof(utodo_snapshot_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (next == NULL) {
        cJSON_Delete(root);
        return ESP_ERR_NO_MEM;
    }
    next->configured = true;
    next->valid = true;
    next->synced_ms = esp_timer_get_time() / 1000;

    const cJSON *rev = cJSON_GetObjectItemCaseSensitive(root, "serverRev");
    if (cJSON_IsNumber(rev)) {
        next->server_rev = (int32_t)rev->valuedouble;
    }

    const cJSON *stats = cJSON_GetObjectItemCaseSensitive(root, "stats");
    if (cJSON_IsObject(stats)) {
        const cJSON *tp = cJSON_GetObjectItemCaseSensitive(stats, "totalPending");
        const cJSON *ov = cJSON_GetObjectItemCaseSensitive(stats, "overdue");
        const cJSON *dt = cJSON_GetObjectItemCaseSensitive(stats, "dueToday");
        const cJSON *d3 = cJSON_GetObjectItemCaseSensitive(stats, "due3d");
        if (cJSON_IsNumber(tp)) next->total_pending = (uint16_t)tp->valuedouble;
        if (cJSON_IsNumber(ov)) next->overdue_count = (uint16_t)ov->valuedouble;
        if (cJSON_IsNumber(dt)) next->due_today_count = (uint16_t)dt->valuedouble;
        if (cJSON_IsNumber(d3)) next->due_3d_count = (uint16_t)d3->valuedouble;
    }

    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "todos");
    if (cJSON_IsArray(arr)) {
        const cJSON *el = NULL;
        cJSON_ArrayForEach(el, arr) {
            if (next->count >= UTODO_MAX_ITEMS) break;
            if (!cJSON_IsObject(el)) continue;
            const cJSON *jid = cJSON_GetObjectItemCaseSensitive(el, "id");
            const cJSON *jtitle = cJSON_GetObjectItemCaseSensitive(el, "title");
            if (!cJSON_IsString(jid) || !cJSON_IsString(jtitle)) continue;

            utodo_item_t *it = &next->items[next->count++];
            (void)strlcpy(it->id, jid->valuestring, sizeof(it->id));
            (void)strlcpy(it->title, jtitle->valuestring, sizeof(it->title));

            const cJSON *jmeta = cJSON_GetObjectItemCaseSensitive(el, "meta");
            if (cJSON_IsString(jmeta)) {
                (void)strlcpy(it->meta, jmeta->valuestring, sizeof(it->meta));
            }
            const cJSON *jdue = cJSON_GetObjectItemCaseSensitive(el, "dueAtMs");
            if (cJSON_IsNumber(jdue) && jdue->valuedouble > 0) {
                it->due_at_ms = (int64_t)jdue->valuedouble;
            }
            const cJSON *jprio = cJSON_GetObjectItemCaseSensitive(el, "priority");
            if (cJSON_IsString(jprio)) {
                it->priority = parse_priority(jprio->valuestring);
            } else {
                it->priority = 1;
            }
            const cJSON *jov = cJSON_GetObjectItemCaseSensitive(el, "overdue");
            it->overdue = cJSON_IsBool(jov) && cJSON_IsTrue(jov);
            const cJSON *jpl = cJSON_GetObjectItemCaseSensitive(el, "isPlatform");
            it->is_platform = cJSON_IsBool(jpl) && cJSON_IsTrue(jpl);
        }
    }
    cJSON_Delete(root);

    bool need_sched_sync = false;
    if (xSemaphoreTake(s_mux, pdMS_TO_TICKS(500)) == pdTRUE) {
        next->version = s_snap->version + 1;
        next->sse_online = s_sse_online;
        next->schedule_synced = s_snap->schedule_synced;
        next->schedule_count = s_snap->schedule_count;
        need_sched_sync = cfg.schedule_sync_enabled &&
                          (!s_snap->schedule_synced || next->server_rev != s_last_sched_rev);
        *s_snap = *next;
        xSemaphoreGive(s_mux);
    }
    heap_caps_free(next);

    ui_schedule_mark_dirty();
    ESP_LOGI(TAG, "云待办同步完成: rev=%ld pending=%u overdue=%u today=%u items=%u",
             (long)s_snap->server_rev, (unsigned)s_snap->total_pending,
             (unsigned)s_snap->overdue_count, (unsigned)s_snap->due_today_count,
             (unsigned)s_snap->count);
    if (need_sched_sync) {
        (void)utodo_client_sync_schedule_now(NULL, 0);
    }
    set_err(err_out, err_cap, "");
    return ESP_OK;
}

void utodo_client_tick(void)
{
    if (!s_inited) {
        return;
    }
    utodo_config_t cfg;
    utodo_client_get_config(&cfg);
    if (!cfg.enabled || !utodo_client_url_valid(cfg.server_url) || cfg.token[0] == '\0') {
        return;
    }
    const int64_t now_ms = esp_timer_get_time() / 1000;
    if (!s_refresh_req && now_ms < s_next_sync_ms) {
        return;
    }
    s_refresh_req = false;
    const esp_err_t err = utodo_client_sync_now(NULL, 0);
    const int iv_min = (err == ESP_OK) ? (s_sse_online ? 30 : (int)cfg.interval_min) : 1;
    const int64_t iv_ms = (int64_t)iv_min * 60000LL;
    s_next_sync_ms = esp_timer_get_time() / 1000 + iv_ms;
}

esp_err_t utodo_client_pair(const char *server_url, const char *pair_code,
                            char *err_out, size_t err_cap)
{
    if (!s_inited || server_url == NULL || pair_code == NULL || pair_code[0] == '\0') {
        set_err(err_out, err_cap, "请填写云端地址和配对码");
        return ESP_ERR_INVALID_ARG;
    }
    char clean_url[UTODO_URL_LEN];
    (void)strlcpy(clean_url, server_url, sizeof(clean_url));
    trim_trailing_slash(clean_url);
    if (!utodo_client_url_valid(clean_url)) {
        set_err(err_out, err_cap, "云端地址格式无效（需 http:// 或 https://）");
        return ESP_ERR_INVALID_ARG;
    }

    utodo_config_t cfg;
    utodo_client_get_config(&cfg);
    if (cfg.device_id[0] == '\0') {
        make_default_device_id(cfg.device_id, sizeof(cfg.device_id));
    }

    cJSON *req = cJSON_CreateObject();
    if (req == NULL) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(req, "pairCode", pair_code);
    cJSON_AddStringToObject(req, "deviceId", cfg.device_id);
    cJSON_AddStringToObject(req, "deviceName", "ESP32-S3-RLCD");
    cJSON_AddStringToObject(req, "platform", "esp32");
    cJSON_AddStringToObject(req, "osInfo", "ESP-IDF 6.1");
    cJSON_AddStringToObject(req, "appVersion", "1.1.0");
    char *req_str = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (req_str == NULL) {
        return ESP_ERR_NO_MEM;
    }

    char full_url[UTODO_URL_LEN + 32];
    snprintf(full_url, sizeof(full_url), "%s/v1/auth/pair-exchange", clean_url);

    int status = 0;
    char *resp = NULL;
    esp_err_t err = do_http_json(HTTP_METHOD_POST, full_url, NULL, cfg.device_id,
                                 req_str, &status, &resp);
    cJSON_free(req_str);
    if (err != ESP_OK) {
        set_err(err_out, err_cap, "配对请求连接失败");
        return err;
    }

    cJSON *root = cJSON_Parse(resp);
    heap_caps_free(resp);
    if (status != 200 || root == NULL) {
        const cJSON *je = root ? cJSON_GetObjectItemCaseSensitive(root, "error") : NULL;
        if (cJSON_IsString(je)) {
            set_err(err_out, err_cap, je->valuestring);
        } else {
            char msg[48];
            snprintf(msg, sizeof(msg), "配对失败 (HTTP %d)", status);
            set_err(err_out, err_cap, msg);
        }
        cJSON_Delete(root);
        return ESP_FAIL;
    }

    const cJSON *jtok = cJSON_GetObjectItemCaseSensitive(root, "token");
    if (!cJSON_IsString(jtok) || jtok->valuestring[0] == '\0') {
        cJSON_Delete(root);
        set_err(err_out, err_cap, "服务端未返回设备令牌");
        return ESP_FAIL;
    }

    cfg.enabled = true;
    (void)strlcpy(cfg.server_url, clean_url, sizeof(cfg.server_url));
    (void)strlcpy(cfg.token, jtok->valuestring, sizeof(cfg.token));
    const cJSON *jdev = cJSON_GetObjectItemCaseSensitive(root, "device");
    if (cJSON_IsObject(jdev)) {
        const cJSON *jdid = cJSON_GetObjectItemCaseSensitive(jdev, "deviceId");
        if (cJSON_IsString(jdid) && jdid->valuestring[0] != '\0') {
            (void)strlcpy(cfg.device_id, jdid->valuestring, sizeof(cfg.device_id));
        }
    }
    cJSON_Delete(root);

    err = utodo_client_save_config(&cfg);
    if (err != ESP_OK) {
        set_err(err_out, err_cap, "保存配对凭据到 NVS 失败");
        return err;
    }
    /* 配对后立即触发一次同步 */
    (void)utodo_client_sync_now(err_out, err_cap);
    return ESP_OK;
}

static esp_err_t push_sync_change(cJSON *change, char *err_out, size_t err_cap)
{
    utodo_config_t cfg;
    utodo_client_get_config(&cfg);
    if (!cfg.enabled || !utodo_client_url_valid(cfg.server_url) || cfg.token[0] == '\0') {
        cJSON_Delete(change);
        set_err(err_out, err_cap, "未配置云待办同步");
        return ESP_ERR_INVALID_STATE;
    }

    cJSON *body = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    if (body == NULL || arr == NULL) {
        cJSON_Delete(change);
        cJSON_Delete(body);
        cJSON_Delete(arr);
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddNumberToObject(body, "protocol", 1);
    cJSON_AddNumberToObject(body, "cursorRev", s_snap ? (double)s_snap->server_rev : 0.0);
    cJSON_AddItemToArray(arr, change);
    cJSON_AddItemToObject(body, "changes", arr);

    char *req_str = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (req_str == NULL) {
        return ESP_ERR_NO_MEM;
    }

    char url[UTODO_URL_LEN + 24];
    snprintf(url, sizeof(url), "%s/v1/sync", cfg.server_url);

    int status = 0;
    char *resp = NULL;
    esp_err_t err = do_http_json(HTTP_METHOD_POST, url, cfg.token, cfg.device_id,
                                 req_str, &status, &resp);
    cJSON_free(req_str);
    if (err != ESP_OK) {
        set_err(err_out, err_cap, "云端同步写入失败");
        return err;
    }
    heap_caps_free(resp);
    if (status != 200) {
        char msg[48];
        snprintf(msg, sizeof(msg), "云端写入拒绝 (HTTP %d)", status);
        set_err(err_out, err_cap, msg);
        return ESP_FAIL;
    }

    /* 写入成功后立即刷新精简待办摘要 */
    (void)utodo_client_sync_now(NULL, 0);
    set_err(err_out, err_cap, "");
    return ESP_OK;
}

esp_err_t utodo_client_create_todo(const char *title, int64_t due_at_ms,
                                   const char *priority, const char *note,
                                   char *err_out, size_t err_cap)
{
    if (!s_inited || title == NULL || title[0] == '\0') {
        set_err(err_out, err_cap, "待办标题为空");
        return ESP_ERR_INVALID_ARG;
    }
    uint32_t r0 = esp_random();
    uint32_t r1 = esp_random();
    uint32_t r2 = esp_random();
    uint32_t r3 = esp_random();
    char id[40];
    snprintf(id, sizeof(id), "man-%08lx%08lx%08lx%08lx",
             (unsigned long)r0, (unsigned long)r1, (unsigned long)r2, (unsigned long)r3);

    const int64_t now_ms = (int64_t)time(NULL) * 1000LL;
    const char *prio = (priority != NULL &&
                        (strcmp(priority, "low") == 0 || strcmp(priority, "normal") == 0 ||
                         strcmp(priority, "high") == 0 || strcmp(priority, "urgent") == 0))
                           ? priority
                           : "normal";

    cJSON *ch = cJSON_CreateObject();
    cJSON *pl = cJSON_CreateObject();
    cJSON *tags = cJSON_CreateArray();
    if (ch == NULL || pl == NULL || tags == NULL) {
        cJSON_Delete(ch);
        cJSON_Delete(pl);
        cJSON_Delete(tags);
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(ch, "kind", "manual_todo");
    cJSON_AddStringToObject(ch, "id", id);
    cJSON_AddNumberToObject(ch, "baseRev", 0);
    cJSON_AddNumberToObject(ch, "updatedAtMs", (double)now_ms);
    cJSON_AddBoolToObject(ch, "deleted", false);

    cJSON_AddStringToObject(pl, "title", title);
    if (due_at_ms > 0) {
        cJSON_AddNumberToObject(pl, "dueAtMs", (double)due_at_ms);
    } else {
        cJSON_AddNullToObject(pl, "dueAtMs");
    }
    cJSON_AddNullToObject(pl, "remindAtMs");
    cJSON_AddStringToObject(pl, "priority", prio);
    cJSON_AddItemToArray(tags, cJSON_CreateString("语音"));
    cJSON_AddItemToObject(pl, "tags", tags);
    cJSON_AddStringToObject(pl, "note", note ? note : "");
    cJSON_AddItemToObject(ch, "payload", pl);

    return push_sync_change(ch, err_out, err_cap);
}

esp_err_t utodo_client_mark_done(const char *todo_id, bool done,
                                 char *err_out, size_t err_cap)
{
    if (!s_inited || todo_id == NULL || todo_id[0] == '\0') {
        set_err(err_out, err_cap, "无效待办 ID");
        return ESP_ERR_INVALID_ARG;
    }
    char flag_id[UTODO_ID_LEN + 8];
    snprintf(flag_id, sizeof(flag_id), "done:%s", todo_id);

    const int64_t now_ms = (int64_t)time(NULL) * 1000LL;
    cJSON *ch = cJSON_CreateObject();
    cJSON *pl = cJSON_CreateObject();
    if (ch == NULL || pl == NULL) {
        cJSON_Delete(ch);
        cJSON_Delete(pl);
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(ch, "kind", "local_flag");
    cJSON_AddStringToObject(ch, "id", flag_id);
    cJSON_AddNumberToObject(ch, "baseRev", 0);
    cJSON_AddNumberToObject(ch, "updatedAtMs", (double)now_ms);
    cJSON_AddBoolToObject(ch, "deleted", false);
    cJSON_AddBoolToObject(pl, "enabled", done);
    cJSON_AddItemToObject(ch, "payload", pl);

    return push_sync_change(ch, err_out, err_cap);
}

/**
 * @file app_state.c
 * @brief 全局状态中枢实现。
 */

#include "app_state.h"

#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/semphr.h"
#include "host_audio.h"

static const char *TAG = "state";

static SemaphoreHandle_t s_mux = NULL;
static app_snapshot_t s_st;

/* ==========================================================================
 * 锁
 * ========================================================================== */
bool app_state_lock(int timeout_ms)
{
    if (s_mux == NULL) {
        return false;
    }
    const TickType_t ticks = (timeout_ms < 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTakeRecursive(s_mux, ticks) == pdTRUE;
}

void app_state_unlock(void)
{
    if (s_mux) {
        xSemaphoreGiveRecursive(s_mux);
    }
}

app_snapshot_t *app_state_raw(void)
{
    return &s_st;
}

/* ==========================================================================
 * 初始化
 * ========================================================================== */
esp_err_t app_state_init(void)
{
    if (s_mux != NULL) {
        return ESP_OK;
    }

    s_mux = xSemaphoreCreateRecursiveMutex();
    ESP_RETURN_ON_FALSE(s_mux != NULL, ESP_ERR_NO_MEM, TAG, "创建互斥锁失败");

    memset(&s_st, 0, sizeof(s_st));

    /* 默认界面偏好 */
    s_st.prefs.time_24h = true;
    s_st.prefs.show_seconds = false;
    s_st.prefs.sched_day_offset = 0;
    s_st.prefs.celsius = true;
    s_st.prefs.weather_interval_min = 30;
    s_st.prefs.redraw_serial = 1;

    s_st.net.wifi_state = NET_STATE_BOOT;
    s_st.net.rssi = 0;

    strncpy(s_st.weather.city, "北京", sizeof(s_st.weather.city) - 1);

    ESP_LOGI(TAG, "状态中枢就绪 (%d 字节快照)", (int)sizeof(app_snapshot_t));
    return ESP_OK;
}

/* ==========================================================================
 * 快照
 * ========================================================================== */
void app_state_snapshot(app_snapshot_t *out)
{
    if (out == NULL) {
        return;
    }

    /* time() 与 localtime_r 不碰共享结构，先在锁外算好 */
    const int64_t now = (int64_t)time(NULL);
    struct tm local = {0};
    {
        /* localtime_r 需要 time_t，这里做一次局部量转发 */
        const time_t t = (time_t)now;
        localtime_r(&t, &local);
    }

    if (!app_state_lock(300)) {
        /* 严禁无锁拷贝 s_st（~1.85 KB 会读到半更新撕裂数据）；超时后返回安全零态 + 当前时间 */
        ESP_LOGW(TAG, "app_state_snapshot 等待锁超时，返回空快照避免撕裂读");
        memset(out, 0, sizeof(*out));
        out->wall_time = now;
        out->local = local;
        return;
    }

    s_st.wall_time = now;
    s_st.local = local;

    *out = s_st;
    app_state_unlock();
}

esp_err_t app_state_host_snapshot(app_host_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!app_state_lock(100)) {
        return ESP_ERR_TIMEOUT;
    }
    *out = s_st.host;
    app_state_unlock();
    return ESP_OK;
}

#define HOST_REPLAY_SLOTS 16

typedef struct {
    char     session_id[HOST_SESSION_LEN];
    uint32_t max_seq;
    uint32_t last_use;
    bool     used;
} host_session_seq_t;

static host_session_seq_t s_host_sessions[HOST_REPLAY_SLOTS];
static uint32_t s_host_session_clock;

esp_err_t app_state_host_commit(const app_host_t *status)
{
    if (status == NULL || status->seq == 0 || status->session_id[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (!app_state_lock(100)) {
        return ESP_ERR_TIMEOUT;
    }

    /* 在最近 16 个历史 session 中做重放检测，防止攻击者交替回放两个旧 session 的签名包 */
    int slot = -1;
    int lru_slot = 0;
    for (int i = 0; i < HOST_REPLAY_SLOTS; i++) {
        if (s_host_sessions[i].used &&
            strcmp(s_host_sessions[i].session_id, status->session_id) == 0) {
            slot = i;
            break;
        }
        if (!s_host_sessions[i].used) {
            if (slot < 0) {
                slot = i;
            }
        } else if (s_host_sessions[i].last_use < s_host_sessions[lru_slot].last_use) {
            lru_slot = i;
        }
    }
    if (slot >= 0 && s_host_sessions[slot].used &&
        strcmp(s_host_sessions[slot].session_id, status->session_id) == 0) {
        if (status->seq <= s_host_sessions[slot].max_seq) {
            app_state_unlock();
            return ESP_ERR_INVALID_STATE;
        }
    } else if (slot < 0) {
        slot = lru_slot;
    }

    s_host_sessions[slot].used = true;
    (void)strlcpy(s_host_sessions[slot].session_id, status->session_id,
                  sizeof(s_host_sessions[slot].session_id));
    s_host_sessions[slot].max_seq = status->seq;
    s_host_sessions[slot].last_use = ++s_host_session_clock;

    const bool keep_local = s_st.host.quota_local;
    const app_host_provider_t kimi = s_st.host.kimi;
    const app_host_provider_t kimi_5h = s_st.host.kimi_5h;
    const app_host_provider_t deepseek = s_st.host.deepseek;
    /* 板端独立语音激活且上位机未接管 EAV1 音频会话时，始终保护板端 AI 状态不被 PC 遥测旧字段覆盖 */
    const bool keep_ai_local = s_st.host.ai_local && !host_audio_is_streaming();
    char saved_ai_state[HOST_AI_STATE_LEN];
    char saved_ai_msg[HOST_AI_MESSAGE_LEN];
    if (keep_ai_local) {
        (void)strlcpy(saved_ai_state, s_st.host.ai_state, sizeof(saved_ai_state));
        (void)strlcpy(saved_ai_msg, s_st.host.ai_message, sizeof(saved_ai_msg));
    }
    s_st.host = *status;
    if (keep_local) {
        s_st.host.kimi = kimi;
        s_st.host.kimi_5h = kimi_5h;
        s_st.host.deepseek = deepseek;
        s_st.host.quota_local = true;
    }
    if (keep_ai_local) {
        (void)strlcpy(s_st.host.ai_state, saved_ai_state, sizeof(s_st.host.ai_state));
        (void)strlcpy(s_st.host.ai_message, saved_ai_msg, sizeof(s_st.host.ai_message));
        s_st.host.ai_local = true;
    }
    s_st.host.valid = true;
    s_st.host.received_ms = esp_timer_get_time() / 1000;
    app_state_unlock();
    return ESP_OK;
}

void app_state_local_voice_update(bool active, const char *state, const char *message)
{
    if (!app_state_lock(100)) {
        return;
    }
    s_st.host.ai_local = active;
    if (active) {
        (void)snprintf(s_st.host.ai_state, sizeof(s_st.host.ai_state), "%s", state ? state : "idle");
        (void)snprintf(s_st.host.ai_message, sizeof(s_st.host.ai_message), "%s", message ? message : "");
    } else {
        s_st.host.ai_state[0] = '\0';
        s_st.host.ai_message[0] = '\0';
    }
    s_st.prefs.redraw_serial++;
    app_state_unlock();
}

void app_state_quota_provider_update(int index, const app_host_provider_t *provider)
{
    if (provider == NULL || index < 0 || index > 2 || !app_state_lock(100)) {
        return;
    }
    if (index == 0) {
        s_st.host.kimi = *provider;
    } else if (index == 1) {
        s_st.host.kimi_5h = *provider;
    } else {
        s_st.host.deepseek = *provider;
    }
    s_st.host.quota_local = true;
    /* 不覆盖 s_st.host.received_ms：该时间戳仅代表上位机遥测鲜度，避免本地额度查询让离线 PC 永不过期 */
    app_state_unlock();
}

void app_state_quota_clear(void)
{
    if (!app_state_lock(100)) {
        return;
    }
    memset(&s_st.host.kimi, 0, sizeof(s_st.host.kimi));
    memset(&s_st.host.kimi_5h, 0, sizeof(s_st.host.kimi_5h));
    memset(&s_st.host.deepseek, 0, sizeof(s_st.host.deepseek));
    s_st.host.quota_local = false;
    app_state_unlock();
}

/* ==========================================================================
 * 便捷写入
 * ========================================================================== */
void app_state_set_indoor(float temp_c, float humidity, bool valid)
{
    if (!app_state_lock(100)) {
        return;
    }
    s_st.indoor.temp_c = temp_c;
    s_st.indoor.humidity = humidity;
    s_st.indoor.valid = valid;
    app_state_unlock();
}

void app_state_set_power(float voltage, uint8_t percent, bool charging, bool valid)
{
    if (!app_state_lock(100)) {
        return;
    }
    s_st.power.voltage = voltage;
    s_st.power.percent = percent;
    s_st.power.charging = charging;
    s_st.power.valid = valid;
    app_state_unlock();
}

void app_state_set_power_source(app_power_src_t src, bool save_mode)
{
    if (!app_state_lock(100)) {
        return;
    }
    s_st.power.source = src;
    s_st.power.save_mode = save_mode;
    app_state_unlock();
}

void app_state_set_wifi(net_state_t state, int8_t rssi, const char *ip, const char *ssid)
{
    if (!app_state_lock(100)) {
        return;
    }
    s_st.net.wifi_state = state;
    if (rssi != 0) {
        s_st.net.rssi = rssi;
    }
    if (ip) {
        strncpy(s_st.net.ip, ip, sizeof(s_st.net.ip) - 1);
        s_st.net.ip[sizeof(s_st.net.ip) - 1] = '\0';
    }
    if (ssid) {
        strncpy(s_st.net.ssid, ssid, sizeof(s_st.net.ssid) - 1);
        s_st.net.ssid[sizeof(s_st.net.ssid) - 1] = '\0';
    }
    app_state_unlock();
}

void app_state_set_ntp(bool synced)
{
    if (!app_state_lock(100)) {
        return;
    }
    s_st.net.ntp_synced = synced;
    if (synced) {
        s_st.net.ntp_last_sync = (int64_t)time(NULL);
    }
    app_state_unlock();
}

void app_state_set_ble(bool advertising, uint8_t clients)
{
    if (!app_state_lock(100)) {
        return;
    }
    s_st.net.ble_advertising = advertising;
    s_st.net.ble_clients = clients;
    app_state_unlock();
}

void app_state_weather_begin(void)
{
    if (!app_state_lock(100)) {
        return;
    }
    s_st.weather.fetching = true;
    app_state_unlock();
}

void app_state_set_city(const char *city)
{
    if (city == NULL || !app_state_lock(100)) {
        return;
    }
    /* strncpy + 手动补 '\0'：city 字段是定长数组，必须保证结尾有终止符 */
    strncpy(s_st.weather.city, city, sizeof(s_st.weather.city) - 1);
    s_st.weather.city[sizeof(s_st.weather.city) - 1] = '\0';
    app_state_unlock();
}

void app_state_weather_fail(int err)
{
    if (!app_state_lock(100)) {
        return;
    }
    s_st.weather.fetching = false;
    s_st.weather.last_error = err;
    app_state_unlock();
}

void app_state_weather_commit(const app_weather_t *w)
{
    if (w == NULL || !app_state_lock(200)) {
        return;
    }
    app_weather_t keep = *w;
    keep.fetching = false;
    keep.last_error = 0;
    keep.updated_at = (int64_t)time(NULL);
    s_st.weather = keep;
    s_st.prefs.redraw_serial++;
    app_state_unlock();

    ESP_LOGI(TAG, "天气已更新: 实况 %d℃ %s, 预报 %d 天, 预警 %d 条",
             keep.now.temp, keep.now.text, keep.day_count, keep.alert_count);
}

void app_state_update_prefs(const app_prefs_t *patch)
{
    if (patch == NULL || !app_state_lock(100)) {
        return;
    }
    if (patch->time_24h != s_st.prefs.time_24h) {
        s_st.prefs.time_24h = patch->time_24h;
    }
    s_st.prefs.show_seconds = patch->show_seconds;
    s_st.prefs.sched_day_offset = patch->sched_day_offset;
    s_st.prefs.celsius = patch->celsius;
    s_st.prefs.weather_interval_min = patch->weather_interval_min;
    s_st.prefs.redraw_serial++;
    app_state_unlock();
}

void app_state_elec_commit(const app_elec_t *e)
{
    if (e == NULL || !app_state_lock(200)) {
        return;
    }
    app_elec_t keep = *e;
    keep.valid = true;
    keep.updated_at = (int64_t)time(NULL);
    keep.link_up = s_st.elec.link_up;      /* 链路状态由 elec 任务单独维护 */
    s_st.elec = keep;
    s_st.prefs.redraw_serial++;
    app_state_unlock();

    /* 不用 %f：内部 RAM 紧张，浮点格式化会拉进一大坨代码 */
    const int cents = (int)(keep.balance * 100.0f + (keep.balance >= 0.0f ? 0.5f : -0.5f));
    const int abs_cents = (cents < 0) ? -cents : cents;
    ESP_LOGI(TAG, "电费已更新: 余额 %s%d.%02d, 用量 %d, 状态 %.11s",
             (cents < 0) ? "-" : "", abs_cents / 100, abs_cents % 100,
             (int)(keep.usage + (keep.usage >= 0.0f ? 0.5f : -0.5f)), keep.status);
}

void app_state_elec_refresh_low(float low_kwh)
{
    if (!app_state_lock(200)) {
        return;
    }
    if (s_st.elec.valid) {
        const bool next_low = (s_st.elec.balance <= low_kwh);
        if (s_st.elec.low != next_low) {
            s_st.elec.low = next_low;
            s_st.prefs.redraw_serial++;
        }
    }
    app_state_unlock();
}

void app_state_svc(app_svc_id_t id, bool ok, uint32_t latency_ms, int code,
                   const char *reason)
{
    if (id < 0 || id >= APP_SVC_COUNT || !app_state_lock(100)) {
        return;
    }
    app_svc_t *s = &s_st.svc[id];
    s->attempted = true;
    s->pending = false;
    s->seq++;
    if (ok) {
        s->ok = true;
        s->latency_ms = latency_ms;
        s->code = 0;
        s->reason[0] = '\0';
        s->at = (int64_t)time(NULL);
    } else {
        s->ok = false;
        s->code = code;
        if (reason != NULL) {
            snprintf(s->reason, sizeof(s->reason), "%s", reason);
        } else {
            s->reason[0] = '\0';
        }
    }
    app_state_unlock();
}

void app_state_svc_pending(app_svc_id_t id, const char *reason)
{
    if (id < 0 || id >= APP_SVC_COUNT || !app_state_lock(100)) {
        return;
    }
    app_svc_t *s = &s_st.svc[id];
    s->attempted = true;
    s->pending = true;
    s->ok = false;
    if (reason != NULL) {
        snprintf(s->reason, sizeof(s->reason), "%s", reason);
    }
    app_state_unlock();
}

uint32_t app_state_svc_seq(app_svc_id_t id)
{
    if (id < 0 || id >= APP_SVC_COUNT || !app_state_lock(100)) {
        return 0;
    }
    const uint32_t seq = s_st.svc[id].seq;
    app_state_unlock();
    return seq;
}

void app_state_elec_link(bool up)
{
    if (!app_state_lock(100)) {
        return;
    }
    if (s_st.elec.link_up != up) {
        s_st.elec.link_up = up;
        s_st.prefs.redraw_serial++;
    }
    app_state_unlock();
}

void app_state_sched_day_step(int delta)
{
    if (!app_state_lock(100)) {
        return;
    }
    int v = (int)s_st.prefs.sched_day_offset + delta;
    if (v < SCHED_DAY_OFFSET_MIN) {
        v = SCHED_DAY_OFFSET_MIN;
    }
    if (v > SCHED_DAY_OFFSET_MAX) {
        v = SCHED_DAY_OFFSET_MAX;
    }
    s_st.prefs.sched_day_offset = (int8_t)v;
    app_state_unlock();
}

void app_state_sched_day_reset(void)
{
    if (!app_state_lock(100)) {
        return;
    }
    s_st.prefs.sched_day_offset = 0;
    app_state_unlock();
}

bool app_state_toggle_hour_format(void)
{
    bool v = true;
    if (!app_state_lock(100)) {
        return v;
    }
    s_st.prefs.time_24h = !s_st.prefs.time_24h;
    s_st.prefs.redraw_serial++;
    v = s_st.prefs.time_24h;
    app_state_unlock();
    return v;
}

/* ==========================================================================
 * 工具
 * ========================================================================== */
void app_state_date_to_weekday(const char *date_iso, char *out, size_t out_len)
{
    static const char *WD[] = {"周日", "周一", "周二", "周三", "周四", "周五", "周六"};

    if (out == NULL || out_len == 0) {
        return;
    }
    out[0] = '\0';

    if (date_iso == NULL || strlen(date_iso) < 10) {
        return;
    }

    int y = 0, m = 0, d = 0;
    if (sscanf(date_iso, "%d-%d-%d", &y, &m, &d) != 3) {
        return;
    }
    if (m < 1 || m > 12 || d < 1 || d > 31 || y < 1970) {
        return;
    }

    /* Sakamoto 算法 */
    static const int t[] = {0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4};
    int yy = (m < 3) ? y - 1 : y;
    const int wd = (yy + yy / 4 - yy / 100 + yy / 400 + t[m - 1] + d) % 7;

    strncpy(out, WD[(wd + 7) % 7], out_len - 1);
    out[out_len - 1] = '\0';
}

/**
 * @file net_services.c
 * @brief Wi-Fi / SNTP / BLE 实现。
 */

#include "net_services.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

#include "app_state.h"
#include "boot_trace.h"
#include "pm_ctl.h"
#include "net_config.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#if CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif
#include "esp_netif.h"
#include "esp_netif_ip_addr.h"
#include "esp_sntp.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"

#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_ble_api.h"
#include "host_ble.h"

static const char *TAG = "net";

/* ---- WiFi 省电参数（调优时只改这两个）---------------------------------
 * LISTEN_INTERVAL：监听间隔，单位 beacon（AP 的 beacon 间隔通常 100ms）
 *   1 = 每 100ms 醒一次；3 = 300ms；5 = 500ms。太大（>10）会让图片/网页
 *   加载明显卡顿，且部分 AP 会踢掉长时间不响应 PS-Poll 的站点。
 * PS 档位在 net_wifi_start() 里设置：WIFI_PS_MAX_MODEM。
 *
 * 真机实测（2026-10-20，同一块板子，P1-1 局部渲染之后）：
 *   MIN_MODEM + li=3 : 核0 5%   网页请求 40~100ms   平均 128MHz / 240M 占 30%
 *   MAX_MODEM + li=5 : 核0 2~3% 网页请求 39~562ms   平均 126MHz / 240M 占 29%
 *   MAX_MODEM + li=3 : 核0 2~4% 网页请求 100~256ms  平均 126MHz / 240M 占 28%
 * 结论：核 0 的 CPU 占用确实降了(5%→3%)，但**整体档位占比几乎没变** ——
 * 因为 240MHz 的时间由"两个核的并集"决定，单靠 WiFi 省电挤不动它。
 * 所以这里选 MAX_MODEM + li=3 折中：省一点电，网页时延仍在可接受范围。
 */
#define APP_WIFI_LISTEN_INTERVAL   3

/* -------------------------------------------------------------------------- */
/* 事件位                                                                      */
/* -------------------------------------------------------------------------- */
#define BIT_CONNECTED     BIT0
#define BIT_GOT_IP        BIT1
#define BIT_FAIL          BIT2

static EventGroupHandle_t s_events = NULL;
static esp_netif_t *s_netif = NULL;
static bool s_wifi_inited = false;
/** 断线重连定时器：不在系统事件任务里 vTaskDelay。 */
static esp_timer_handle_t s_reconnect_timer = NULL;
static volatile bool s_auto_reconnect = true;
/** netif 是否已创建（等价于「lwIP tcpip 线程已存在」）。SNTP 依赖它。 */
static volatile bool s_netif_ready = false;

static volatile bool s_connected = false;
static volatile int8_t s_rssi = 0;
static char s_ip[16] = {0};
static char s_ssid[33] = {0};

static net_time_sync_cb_t s_time_cb = NULL;
static void *s_time_user = NULL;
static volatile int64_t s_last_sync = -1;
static volatile bool s_ntp_started = false;
/** net_time_start() 是否已被调用过（真正的 esp_sntp_init 可能被推迟） */
static volatile bool s_time_requested = false;
static char s_tz[32] = {0};

/** SNTP 回调只置位；由 net_task 在普通任务上下文回写 RTC（I2C 会阻塞）。 */
static portMUX_TYPE s_rtc_sync_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_rtc_sync_pending = false;

/* SNTP 服务器名（运行期可改，见 net_time_set_servers） */
static char s_ntp_srv[3][48] = {
    APP_SNTP_SERVER_1,
    APP_SNTP_SERVER_2,
    APP_SNTP_SERVER_3,
};
/** 发起校时的时刻（毫秒），用来算"多久校上" */
static volatile int64_t s_sntp_kick_ms = 0;

/* ==========================================================================
 * SNTP 的启动时机（这里踩过一次断言，务必看清）
 *
 *   esp_sntp_setoperatingmode() 内部会调用 tcpip_callback()，而 lwIP 的
 *   tcpip 线程只有在**第一个 netif 被创建之后**才存在
 *   （esp_netif_create_default_wifi_sta → esp_netif_new → esp_netif_init
 *     会启动该线程）。
 *
 *   所以在 net_wifi_start() 之前调用 net_time_start() 会直接触发：
 *       assert failed: tcpip_callback  tcpip.c:318 (Invalid mbox)
 *   崩溃任务名是 "tiT"（tcpip 线程），现象很容易被误判为内存问题。
 *
 *   处理方式：net_time_start() 只记录请求；如果 tcpip 线程还没起来，
 *   就把真正的初始化推迟到拿到 IP 的那一刻（见 IP_EVENT_STA_GOT_IP
 *   分支里的 net_sntp_apply()）。这样调用顺序怎么写都不会崩。
 * ========================================================================== */
static void net_sntp_apply(void);   /* 定义在 sntp_sync_cb 之后 */

/* ==========================================================================
 * NVS
 * ========================================================================== */
static esp_err_t ensure_nvs(void)
{
    /* 默认 NVS 由 net_config_nvs_init() 统一初始化（app_main 在
     * net_config_load 之前调用）。这里保留一次幂等兜底：
     * nvs_flash_init() 重复调用会直接返回上次结果，不会重复擦除。 */
    return net_config_nvs_init();
}

/* ==========================================================================
 * Wi-Fi 事件
 * ========================================================================== */
#define WIFI_RECONNECT_DELAY_US (3LL * 1000 * 1000)

static void wifi_reconnect_timer_cb(void *arg)
{
    (void)arg;
    if (s_wifi_inited && s_auto_reconnect && !s_connected) {
        ESP_LOGI(TAG, "重连定时器触发");
        esp_wifi_connect();
    }
}

static void wifi_cancel_reconnect(void)
{
    if (s_reconnect_timer != NULL) {
        (void)esp_timer_stop(s_reconnect_timer);    /* 未启动时返回 INVALID_STATE，忽略 */
    }
}

/** 幂等地安排一次 3 秒后的重连；重复断开只会重置计时。 */
static void wifi_schedule_reconnect(void)
{
    if (s_reconnect_timer == NULL || !s_auto_reconnect) {
        return;
    }
    wifi_cancel_reconnect();
    const esp_err_t err = esp_timer_start_once(s_reconnect_timer, WIFI_RECONNECT_DELAY_US);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "安排重连失败: %s", esp_err_to_name(err));
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;

    if (base == WIFI_EVENT) {
        switch (id) {
        case WIFI_EVENT_STA_START:
            ESP_LOGI(TAG, "Wi-Fi 启动，开始连接 '%s' ...", s_ssid);
            app_state_set_wifi(NET_STATE_CONNECTING, 0, NULL, s_ssid);
            wifi_cancel_reconnect();
            esp_wifi_connect();
            break;

        case WIFI_EVENT_STA_CONNECTED:
            ESP_LOGI(TAG, "已接入 AP，等待 DHCP ...");
            wifi_cancel_reconnect();
            break;

        case WIFI_EVENT_STA_DISCONNECTED: {
            const wifi_event_sta_disconnected_t *d = (const wifi_event_sta_disconnected_t *)data;
            s_connected = false;
            xEventGroupClearBits(s_events, BIT_CONNECTED | BIT_GOT_IP);
            ESP_LOGW(TAG, "断开 (reason=%d)，3 秒后异步重连", d ? d->reason : -1);
            app_state_set_wifi(NET_STATE_DISCONNECTED, 0, NULL, s_ssid);
            /* ★ 系统事件任务里不能 vTaskDelay：用 esp_timer 单次定时器，
             *   重复断开时 stop+restart，不会堆积多个重连。 */
            wifi_schedule_reconnect();
            break;
        }
        default:
            break;
        }
        return;
    }

    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
        snprintf(s_ip, sizeof(s_ip), IPSTR, IP2STR(&ev->ip_info.ip));
        s_connected = true;

        wifi_ap_record_t ap = {0};
        if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
            s_rssi = ap.rssi;
        }

        xEventGroupSetBits(s_events, BIT_GOT_IP | BIT_CONNECTED);
        ESP_LOGI(TAG, "获得 IP: %s  RSSI=%d dBm", s_ip, s_rssi);
        app_state_set_wifi(NET_STATE_CONNECTED, s_rssi, s_ip, s_ssid);
        char detail[48];
        (void)snprintf(detail, sizeof(detail), "已连接  %ddBm", s_rssi);
        boot_trace_log("Wi-Fi", detail);

        /* tcpip 线程此时一定已就绪：如果之前请求过 SNTP 但被推迟，现在补上 */
        if (s_time_requested && !s_ntp_started) {
            net_sntp_apply();
        }
    }
}

static void fill_sta_config(wifi_config_t *wc, const app_config_t *cfg)
{
    memset(wc, 0, sizeof(*wc));
    (void)strlcpy((char *)wc->sta.ssid, cfg->wifi_ssid, sizeof(wc->sta.ssid));
    (void)strlcpy((char *)wc->sta.password, cfg->wifi_password, sizeof(wc->sta.password));
    /* 已配置密码时禁止降级连接到无密码开放热点（防同名伪造 AP）；开放网络才允许 OPEN */
    wc->sta.threshold.authmode =
        (cfg->wifi_password[0] != '\0') ? WIFI_AUTH_WPA_WPA2_PSK : WIFI_AUTH_OPEN;
    wc->sta.pmf_cfg.capable = true;
    wc->sta.pmf_cfg.required = false;
    /* ★ 监听间隔：每 N 个 beacon 才醒一次。默认 1（每 100ms 醒），
     *   调到 5 后约 500ms 醒一次 —— 实测能把核 0 的占用压下来。
     *   代价：下行数据（MQTT 下发、网页包）最多晚 ~400ms 才被收下。 */
    wc->sta.listen_interval = APP_WIFI_LISTEN_INTERVAL;
}

/* ==========================================================================
 * Wi-Fi 启动
 * ========================================================================== */
esp_err_t net_wifi_start(const app_config_t *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    (void)strlcpy(s_ssid, cfg->wifi_ssid, sizeof(s_ssid));
    s_auto_reconnect = true;

    if (s_wifi_inited) {
        /* 换 SSID 或重连：保留认证门限、PMF 与监听间隔 */
        wifi_cancel_reconnect();
        wifi_config_t wc;
        fill_sta_config(&wc, cfg);
        esp_wifi_set_config(WIFI_IF_STA, &wc);
        esp_wifi_disconnect();
        esp_wifi_connect();
        return ESP_OK;
    }

    ESP_RETURN_ON_ERROR(ensure_nvs(), TAG, "nvs_flash_init");

    s_events = xEventGroupCreate();
    ESP_RETURN_ON_FALSE(s_events != NULL, ESP_ERR_NO_MEM, TAG, "创建事件组失败");

    if (s_reconnect_timer == NULL) {
        const esp_timer_create_args_t targs = {
            .callback = wifi_reconnect_timer_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "wifi_re",
        };
        const esp_err_t terr = esp_timer_create(&targs, &s_reconnect_timer);
        if (terr != ESP_OK) {
            s_reconnect_timer = NULL;
            ESP_LOGE(TAG, "创建重连定时器失败: %s（断线后不会自动重连）",
                     esp_err_to_name(terr));
        }
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    s_netif = esp_netif_create_default_wifi_sta();
    ESP_RETURN_ON_FALSE(s_netif != NULL, ESP_FAIL, TAG, "创建 netif 失败");
    /* 走到这里 lwIP 的 tcpip 线程已经起来了：SNTP 之类的 lwIP 应用可以用了 */
    s_netif_ready = true;

    const wifi_init_config_t init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_cfg), TAG, "esp_wifi_init");

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                        &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                        &wifi_event_handler, NULL, NULL));

    wifi_config_t wc;
    fill_sta_config(&wc, cfg);

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set_mode");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &wc), TAG, "set_config");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start");

    /* 省电档：
     *   MIN_MODEM —— 每个 beacon 都醒（省电有限，但时延小）
     *   MAX_MODEM —— 只在 DTIM/监听间隔窗口醒（更省电，时延变大）
     * 实测（见 docs/power_plan.md §9.19）：MAX_MODEM 只把核 0 的 CPU 从 5% 降到 3%，
     * 整机 240MHz 档位占比几乎没变，却把网页时延从 40~100ms 拉到 100~256ms。
     * 收益不值这个代价，所以**回退到 MIN_MODEM**；想再试只需把下面这行改成 MAX。 */
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));

    s_wifi_inited = true;

    if (cfg->wifi_ssid[0] == '\0') {
        ESP_LOGW(TAG, "Wi-Fi SSID 为空 —— 请在 net_config.h 或 NVS 里配置后重启");
        app_state_set_wifi(NET_STATE_FAILED, 0, NULL, "");
    }
    return ESP_OK;
}

bool net_is_connected(void)
{
    return s_connected;
}

int8_t net_rssi(void)
{
    return s_rssi;
}

const char *net_ip_string(void)
{
    return s_ip;
}

/* ==========================================================================
 * Wi-Fi 省电（电池模式）：两级 modem sleep
 *
 *   ① 进入电池模式后先保持 MIN_MODEM —— 省电有限但响应快，用来把
 *      天气 / 电费 / 校时三个服务的数据都取到；
 *   ② 三个服务都 ready 之后，切到 MAX_MODEM（深度 modem sleep）；
 *   ③ 按键或网页唤醒 → 临时回 MIN_MODEM 5 分钟（网页快），到点自动回 MAX_MODEM。
 *
 * 之前试过"直接 esp_wifi_stop() 关射频"，省电更多但网页整个不可用；
 * 现在按用户要求改成 modem sleep，网页始终能访问（慢一点）。
 * ========================================================================== */
#define DUTY_MANUAL_S        300    /* 手动唤醒：MIN_MODEM 5 分钟 */

static bool s_dbg_w, s_dbg_e, s_dbg_n;
static bool     s_duty_enabled;         /* 电池模式 */
static bool     s_deep_ps;              /* 当前是否为 MAX_MODEM */
static bool     s_host_ps_none;         /* 主机数据流期间临时 WIFI_PS_NONE */
static int64_t  s_fast_until_us;        /* 手动/服务就绪前的 MIN_MODEM 截止时刻 */
static int64_t  s_host_fast_until_us;   /* 最后一个主机数据包 + 500ms */

/* 数据"够新"的时限：太旧说明还要再拉一次，这时候不能进深睡 */
#define READY_WEATHER_MAX_AGE_S   (45 * 60)
#define READY_ELEC_MAX_AGE_S      (45 * 60)
#define READY_NTP_MAX_AGE_S       (3 * 3600)

/**
 * 判定依据是 svc[]（每个外部服务"最近一次尝试是否成功 + 成功时刻"），
 * 而不是各业务结构里的 updated_at —— 后者在"连上了但数据还没解析"时会为 0。
 */
bool net_services_ready(void)
{
    app_svc_t w = {0};
    app_svc_t m = {0};
    app_svc_t n = {0};
    if (app_state_lock(100)) {
        const app_snapshot_t *raw = app_state_raw();
        w = raw->svc[APP_SVC_WEATHER];
        m = raw->svc[APP_SVC_MQTT];
        n = raw->svc[APP_SVC_NTP];
        app_state_unlock();
    }

    const int64_t now = (int64_t)time(NULL);
    const bool weather_ok = w.ok && w.at > 0 && (now - w.at) < READY_WEATHER_MAX_AGE_S;
    const bool elec_ok = m.ok && m.at > 0 && (now - m.at) < READY_ELEC_MAX_AGE_S;
    const bool time_ok = n.ok && n.at > 0 && (now - n.at) < READY_NTP_MAX_AGE_S;

    s_dbg_w = weather_ok;
    s_dbg_e = elec_ok;
    s_dbg_n = time_ok;
    /* NTP 不计入硬性条件：板上有带电池的 RTC，校时失败不该让设备永远不省电。
     * 天气（内容）和电费（MQTT 数据）是必须的。 */
    return weather_ok && elec_ok;
}

void net_wifi_apply_official_ls(void)
{
#if CONFIG_PM_ENABLE
    /* 官方《Wi-Fi 场景低功耗模式》Auto Light-sleep 推荐配置 */
    esp_pm_config_t cfg = {
        .max_freq_mhz = 240,
        .min_freq_mhz = 40,          /* = CONFIG_XTAL_FREQ */
        .light_sleep_enable = true,
    };
    const esp_err_t err = esp_pm_configure(&cfg);
    ESP_LOGW(TAG, "【官方配置】esp_pm_configure(240,40,light_sleep=true): %s",
             esp_err_to_name(err));
#endif
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
}

void net_wifi_power_test(bool on)
{
    if (!s_wifi_inited) {
        return;
    }
    if (on) {
        ESP_LOGW(TAG, "【测试】射频开");
        s_auto_reconnect = true;
        wifi_cancel_reconnect();
        esp_err_t err = esp_wifi_start();
        if (err == ESP_OK) {
            err = esp_wifi_connect();
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "射频开启/连接失败: %s", esp_err_to_name(err));
        }
    } else {
        ESP_LOGW(TAG, "【测试】射频关");
        /* 先停自动重连，否则断开事件会把刚关掉的射频又拉起来。 */
        s_auto_reconnect = false;
        wifi_cancel_reconnect();
        (void)esp_wifi_stop();
    }
}

void net_services_ready_debug(bool *w, bool *e, bool *n)
{
    if (w) {
        *w = s_dbg_w;
    }
    if (e) {
        *e = s_dbg_e;
    }
    if (n) {
        *n = s_dbg_n;
    }
}

bool net_wifi_deep_ps(void)
{
    return s_deep_ps;
}

static portMUX_TYPE s_ps_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_ble_inited = false;
static wifi_ps_type_t s_applied_ps = WIFI_PS_MIN_MODEM;

static void apply_ps(bool deep)
{
    bool deep_changed = false;
    bool host_fast = false;
    bool mode_changed = false;
    wifi_ps_type_t mode = WIFI_PS_MIN_MODEM;
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_ps_mux);
    host_fast = now < s_host_fast_until_us;
    /* Wi-Fi 与 BLE 共存时 ESP-IDF 禁止 WIFI_PS_NONE，最高合法响应档为 WIFI_PS_MIN_MODEM */
    const bool allow_none = !s_ble_inited;
    mode = (host_fast && allow_none) ? WIFI_PS_NONE :
           (host_fast ? WIFI_PS_MIN_MODEM :
           (deep ? WIFI_PS_MAX_MODEM : WIFI_PS_MIN_MODEM));
    if (s_deep_ps != deep || s_host_ps_none != host_fast) {
        deep_changed = (s_deep_ps != deep);
        s_deep_ps = deep;
        s_host_ps_none = host_fast;
    }
    if (mode != s_applied_ps) {
        s_applied_ps = mode;
        mode_changed = true;
    }
    portEXIT_CRITICAL(&s_ps_mux);
    if (!mode_changed) {
        return;
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_ps(mode));
    if (mode == WIFI_PS_NONE) {
        ESP_LOGD(TAG, "Wi-Fi 省电档 → NONE（主机数据流）");
    } else if (deep_changed) {
        ESP_LOGW(TAG, "Wi-Fi 省电档 → %s", mode == WIFI_PS_MAX_MODEM ? "MAX_MODEM（深睡）" : "MIN_MODEM（响应快）");
    } else {
        ESP_LOGD(TAG, "Wi-Fi 省电档 → %s（主机流切换）",
                 mode == WIFI_PS_MAX_MODEM ? "MAX_MODEM" : "MIN_MODEM");
    }
}

void net_host_activity(uint32_t duration_ms)
{
    if (!s_wifi_inited) {
        return;
    }
    const int64_t until = esp_timer_get_time() + (int64_t)duration_ms * 1000;
    bool deep = false;
    portENTER_CRITICAL(&s_ps_mux);
    if (until > s_host_fast_until_us) {
        s_host_fast_until_us = until;
    }
    deep = s_deep_ps;
    portEXIT_CRITICAL(&s_ps_mux);
    apply_ps(deep);
}

void net_duty_set_enabled(bool on)
{
    if (s_duty_enabled == on) {
        return;
    }
    s_duty_enabled = on;
    if (!on) {
        portENTER_CRITICAL(&s_ps_mux);
        s_fast_until_us = 0;
        portEXIT_CRITICAL(&s_ps_mux);
        apply_ps(false);
        ESP_LOGW(TAG, "Wi-Fi 省电档 → MIN_MODEM（插电，全速）");
        return;
    }
    /* 进入电池模式：先给 90 秒"快速窗口"把服务都取到 */
    const int64_t until = esp_timer_get_time() + 90 * 1000000LL;
    portENTER_CRITICAL(&s_ps_mux);
    s_fast_until_us = until;
    portEXIT_CRITICAL(&s_ps_mux);
    apply_ps(false);
    ESP_LOGW(TAG, "进入电池省电：先 MIN_MODEM 取数，服务齐了再进 MAX_MODEM");
}

bool net_duty_enabled(void)
{
    return s_duty_enabled;
}

void net_duty_wake(uint32_t seconds)
{
    if (!s_duty_enabled) {
        return;                     /* 插电模式本来就是 MIN_MODEM */
    }
    if (seconds == 0) {
        seconds = DUTY_MANUAL_S;
    }
    const int64_t until = esp_timer_get_time() + (int64_t)seconds * 1000000LL;
    portENTER_CRITICAL(&s_ps_mux);
    if (until > s_fast_until_us) {
        s_fast_until_us = until;
    }
    portEXIT_CRITICAL(&s_ps_mux);
    apply_ps(false);
    ESP_LOGW(TAG, "手动唤醒：MIN_MODEM %u 秒", (unsigned)seconds);
}

void net_duty_tick(void)
{
    if (!s_duty_enabled) {
        apply_ps(false);
        return;
    }
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_ps_mux);
    const int64_t fast_until = s_fast_until_us;
    portEXIT_CRITICAL(&s_ps_mux);

    /* 手动窗口内 or 还没取齐服务 → MIN_MODEM */
    if (now < fast_until || !net_services_ready()) {
        apply_ps(false);
        return;
    }
    /* 服务齐了、也没人要求快 → 深度 modem sleep */
    apply_ps(true);
}

bool net_duty_window_open(void)
{
    /* 兼容旧接口：现在"窗口"表示"响应快的 MIN_MODEM 阶段" */
    return !s_duty_enabled || !s_deep_ps;
}

uint32_t net_duty_next_in_s(void)
{
    return 0;
}

void net_duty_set_params(uint32_t period_s, uint32_t window_s)
{
    (void)period_s;
    (void)window_s;
    /* 改成 modem sleep 之后不再有"周期开关射频"，参数保留为空实现 */
}

void net_wifi_set_ps_mode(bool save)
{
    if (!s_wifi_inited) {
        return;
    }
    /* ★ 实测：电池模式把 Wi-Fi 换到 MAX_MODEM，网页请求会直接超时 ——
     *   li=3 时下行最多要等 3 个 beacon（300ms），TCP 握手几个来回就是几秒。
     *   用户要求"网页服务保持可用"，所以两种模式都用 MIN_MODEM，
     *   省电收益改从"固定 80MHz + 之后的 light-sleep"拿。 */
    (void)save;
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_ps(WIFI_PS_MIN_MODEM));
}

esp_err_t net_wifi_reconnect(void)
{
    if (!s_wifi_inited) {
        return ESP_ERR_INVALID_STATE;
    }
    s_auto_reconnect = true;
    wifi_cancel_reconnect();
    esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(200));
    return esp_wifi_connect();
}

/* ==========================================================================
 * SNTP
 * ========================================================================== */
static void sntp_sync_cb(struct timeval *tv)
{
    (void)tv;
    s_last_sync = (int64_t)time(NULL);
    ESP_LOGI(TAG, "SNTP 已同步，系统时间 = %lld", (long long)s_last_sync);
    app_state_set_ntp(true);
    boot_trace_log("NTP", "校时成功");

    /* 回调上下文（lwIP/SNTP）不适合直接写 I2C；只置标志，由 net_task 完成。 */
    portENTER_CRITICAL(&s_rtc_sync_mux);
    s_rtc_sync_pending = true;
    portEXIT_CRITICAL(&s_rtc_sync_mux);

    /* 网页控制台要显示"多少毫秒"：这里报的是"从发起校时到拿到时间"的耗时
       （含首次 DNS + 重传），不是纯网络 RTT —— 对排障更有意义 */
    if (s_sntp_kick_ms > 0) {
        const uint32_t ms = (uint32_t)(esp_timer_get_time() / 1000 - s_sntp_kick_ms);
        app_state_svc(APP_SVC_NTP, true, ms, 0, NULL);
        ESP_LOGI(TAG, "校时耗时 %u ms", (unsigned)ms);
    }

    if (s_time_cb) {
        s_time_cb(s_time_user);
    }
}

/** 真正启动 SNTP。调用前提：lwIP tcpip 线程已存在（s_netif_ready）。 */
static void net_sntp_apply(void)
{
    if (s_ntp_started) {
        s_sntp_kick_ms = esp_timer_get_time() / 1000;
        esp_sntp_restart();
        return;
    }

    /* 服务器地址优先取 NVS 配置（网页可以改），没配置才用编译期默认值。
     * 这里拿一份完整快照：保存配置会整体替换 net_config 内部结构体，
     * 不能长期持有它内部数组的指针。 */
    app_config_t c;
    if (net_config_snapshot(&c) == ESP_OK) {
        if (c.ntp1[0] != '\0') {
            (void)snprintf(s_ntp_srv[0], sizeof(s_ntp_srv[0]), "%s", c.ntp1);
        }
        if (c.ntp2[0] != '\0') {
            (void)snprintf(s_ntp_srv[1], sizeof(s_ntp_srv[1]), "%s", c.ntp2);
        }
        if (c.ntp3[0] != '\0') {
            (void)snprintf(s_ntp_srv[2], sizeof(s_ntp_srv[2]), "%s", c.ntp3);
        }
    }

    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, s_ntp_srv[0]);
    esp_sntp_setservername(1, s_ntp_srv[1][0] ? s_ntp_srv[1] : NULL);
    esp_sntp_setservername(2, s_ntp_srv[2][0] ? s_ntp_srv[2] : NULL);
    sntp_set_time_sync_notification_cb(sntp_sync_cb);
    esp_sntp_init();

    s_ntp_started = true;
    s_sntp_kick_ms = esp_timer_get_time() / 1000;
    /* 先记成"已发起、还没同步"：网页上能立刻看到"不通"，而不是"尚未尝试" */
    app_state_svc_pending(APP_SVC_NTP, "已发起校时，等待服务器响应");
    ESP_LOGI(TAG, "SNTP 已启动: %s / %s / %s",
             s_ntp_srv[0], s_ntp_srv[1], s_ntp_srv[2]);
}

void net_apply_timezone(const char *tz)
{
    if (tz == NULL || tz[0] == '\0') {
        return;
    }
    if (strcmp(s_tz, tz) == 0) {
        return;                     /* 幂等：net_time_start 会再调用一次 */
    }

    snprintf(s_tz, sizeof(s_tz), "%s", tz);
    setenv("TZ", s_tz, 1);
    tzset();
    ESP_LOGI(TAG, "时区已设为 %s（epoch/localtime 解释一致）", s_tz);
}

esp_err_t net_time_start(const char *tz, net_time_sync_cb_t cb, void *user)
{
    /* 6 小时重校时用 net_time_start(NULL, NULL, NULL)；不要因此清掉
     * 首次启动时注册的回调。 */
    if (cb != NULL) {
        s_time_cb = cb;
        s_time_user = user;
    }
    s_time_requested = true;

    /* 只设 TZ，不启动 SNTP：main 会在读 RTC 之前调用 net_apply_timezone()，
       这里再调用一次是幂等兜底。 */
    net_apply_timezone(tz);

    /* tcpip 线程还没起来就先只记录请求，等拿到 IP 再真正启动 SNTP。
       直接调用会触发 assert(tcpip_callback ... Invalid mbox)。 */
    if (!s_netif_ready) {
        ESP_LOGI(TAG, "SNTP 请求已记录，等 WiFi 网卡就绪后再启动");
        return ESP_OK;
    }

    net_sntp_apply();
    return ESP_OK;
}

void net_time_set_servers(const char *s1, const char *s2, const char *s3)
{
    const char *in[3] = { s1, s2, s3 };
    if (!s_ntp_started) {
        for (int i = 0; i < 3; i++) {
            if (in[i] != NULL) {
                (void)snprintf(s_ntp_srv[i], sizeof(s_ntp_srv[i]), "%s", in[i]);
            }
        }
        /* SNTP 还没起来：名字已经存好，等 net_sntp_apply() 用 */
        ESP_LOGI(TAG, "NTP 服务器已记录（SNTP 尚未启动）: %s / %s / %s",
                 s_ntp_srv[0], s_ntp_srv[1], s_ntp_srv[2]);
        return;
    }

    /* 先停用 SNTP 再就地修改 s_ntp_srv[]，避免与 lwIP tcpip 线程读域名指针竞态 */
    esp_sntp_stop();
    for (int i = 0; i < 3; i++) {
        if (in[i] != NULL) {
            (void)snprintf(s_ntp_srv[i], sizeof(s_ntp_srv[i]), "%s", in[i]);
        }
    }
    esp_sntp_setservername(0, s_ntp_srv[0]);
    esp_sntp_setservername(1, s_ntp_srv[1][0] ? s_ntp_srv[1] : NULL);
    esp_sntp_setservername(2, s_ntp_srv[2][0] ? s_ntp_srv[2] : NULL);
    s_sntp_kick_ms = esp_timer_get_time() / 1000;
    esp_sntp_init();
    app_state_svc_pending(APP_SVC_NTP, "已发起校时，等待服务器响应");
    ESP_LOGI(TAG, "NTP 服务器已更新并重新校时: %s / %s / %s",
             s_ntp_srv[0], s_ntp_srv[1], s_ntp_srv[2]);
}

int64_t net_time_seconds_since_sync(void)
{
    if (s_last_sync < 0) {
        return -1;
    }
    return (int64_t)time(NULL) - s_last_sync;
}

bool net_time_take_rtc_sync_request(void)
{
    bool pending;
    portENTER_CRITICAL(&s_rtc_sync_mux);
    pending = s_rtc_sync_pending;
    s_rtc_sync_pending = false;
    portEXIT_CRITICAL(&s_rtc_sync_mux);
    return pending;
}

/* ==========================================================================
 * BLE：只做广播，用于状态指示与后续扩展
 * ========================================================================== */
static volatile uint8_t s_ble_clients = 0;
static esp_ble_adv_params_t s_ble_adv_params = {
    .adv_int_min = 0x00A0,          /* 100ms */
    .adv_int_max = 0x00F0,          /* 150ms */
    .adv_type = ADV_TYPE_IND,
    .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
    .channel_map = ADV_CHNL_ALL,
    .adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
};

static void ble_gap_cb(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_GAP_BLE_ADV_DATA_SET_COMPLETE_EVT:
        if (param->adv_data_cmpl.status == ESP_BT_STATUS_SUCCESS) {
            const esp_err_t aerr = esp_ble_gap_start_advertising(&s_ble_adv_params);
            if (aerr != ESP_OK) {
                ESP_LOGE(TAG, "start_advertising: %s", esp_err_to_name(aerr));
            }
        } else {
            ESP_LOGW(TAG, "BLE 广播数据配置失败: %d", param->adv_data_cmpl.status);
        }
        break;

    case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
        if (param->adv_start_cmpl.status == ESP_BT_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "BLE 广播已启动");
            app_state_set_ble(true, s_ble_clients);
        } else {
            ESP_LOGW(TAG, "BLE 广播启动失败: %d", param->adv_start_cmpl.status);
            app_state_set_ble(false, s_ble_clients);
        }
        break;

    case ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT:
        ESP_LOGI(TAG, "BLE 广播已停止");
        app_state_set_ble(false, s_ble_clients);
        break;

    case ESP_GAP_BLE_UPDATE_CONN_PARAMS_EVT:
        break;

    default:
        break;
    }
}

esp_err_t net_ble_start(const char *device_name)
{
    if (s_ble_inited) {
        return esp_ble_gap_start_advertising(&s_ble_adv_params);
    }

    /* 释放经典蓝牙占用的内存，只保留 BLE。
     * 注意：只有在 sdkconfig 里显式设置了 CONFIG_BT_CLASSIC_ENABLED=n 时
     * 这个调用才会成功；否则会返回错误（不影响 BLE 功能，仅多占一点 RAM）。 */
    const esp_err_t rel = esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT);
    if (rel != ESP_OK) {
        ESP_LOGD(TAG, "经典蓝牙内存未释放 (%s)，可忽略", esp_err_to_name(rel));
    }

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_bt_controller_init(&bt_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bt_controller_init: %s", esp_err_to_name(err));
        return err;
    }
    err = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bt_controller_enable: %s", esp_err_to_name(err));
        return err;
    }
    err = esp_bluedroid_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bluedroid_init: %s", esp_err_to_name(err));
        return err;
    }
    err = esp_bluedroid_enable();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bluedroid_enable: %s", esp_err_to_name(err));
        return err;
    }
    err = esp_ble_gap_register_callback(ble_gap_cb);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "gap_register_callback: %s", esp_err_to_name(err));
        return err;
    }
    err = host_ble_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "host_ble_start: %s", esp_err_to_name(err));
        return err;
    }

    /* 广播数据：只放设备名。
     * ★ 曾出现过 "BTM_BleWriteAdvData, Partial data write into ADV"：
     *   传统 BLE 广播包上限 **31 字节**，而每条 AD 结构还要占
     *   1 字节长度 + 1 字节类型。原配置里带 appearance(2)、
     *   txpower、16bit UUID 等，加上 21 字节的设备名直接超限被截断。
     *   这里只保留 flags(3B) + 完整设备名(2B 头 + N 字节)，
     *   并把设备名控制在 20 字节以内，确保不超 31。 */
    static esp_ble_adv_data_t adv_data = {
        .set_scan_rsp = false,
        .include_name = true,
        .include_txpower = false,
        .min_interval = 0x0006,
        .max_interval = 0x0010,
        .appearance = 0,               /* 0 = 不上报，省 4 字节 */
        .manufacturer_len = 0,
        .p_manufacturer_data = NULL,
        .service_data_len = 0,
        .p_service_data = NULL,
        .service_uuid_len = 0,
        .p_service_uuid = NULL,
        .flag = (ESP_BLE_ADV_FLAG_GEN_DISC | ESP_BLE_ADV_FLAG_BREDR_NOT_SPT),
    };
    if (device_name) {
        esp_ble_gap_set_device_name(device_name);
    }
    err = esp_ble_gap_config_adv_data(&adv_data);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "config_adv_data: %s", esp_err_to_name(err));
        return err;
    }

    s_ble_inited = true;
    /* 若此前处于 WIFI_PS_NONE，启用 BLE 后立即回到共存合法的 MIN_MODEM */
    apply_ps(s_deep_ps);
    return ESP_OK;
}

uint8_t net_ble_stop(void)
{
    if (!s_ble_inited) {
        return 0;
    }
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_ble_gap_stop_advertising());
    app_state_set_ble(false, s_ble_clients);
    return s_ble_clients;
}

/**
 * @file web_server.c
 * @brief 内置网页控制台（esp_http_server）。
 *
 * 设计取舍：
 *   · 页面用 gzip 内嵌进 .rodata（tools/build_web.py 生成），不挂 SPIFFS——
 *     设备上已经有课表 NVS、storage 分区也空着，但为了一个 4KB 的页面去
 *     初始化文件系统不值得，而且内嵌后"页面和固件同一个版本"，不会出现
 *     页面调用了固件里不存在的接口。
 *   · OTA 走**原始二进制 POST**（而不是 multipart）：有 SD 卡时先暂存再写
 *     Flash；无卡时边收边写备用 OTA 分区。
 *   · 所有 JSON 都用 cJSON 组（组件里已有 vendored cJSON），不手拼字符串。
 */

#include "web_server.h"

#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "app_state.h"
#include "power_model.h"
#include "pm_ctl.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_random.h"
#include "security_util.h"
#if CONFIG_PM_ENABLE
#include "esp_pm.h"
#endif
#include "power_source.h"
#include "bsp_lvgl.h"
#include "bsp_sdcard.h"
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_http_server.h"
#include "electricity.h"
#include "ical.h"
#include "log_capture.h"
#include "net_config.h"
#include "net_services.h"
#include "proactive_alert.h"
#include "quota_client.h"
#include "quota_config.h"
#include "scheduler.h"
#include "sd_log.h"
#include "utodo_client.h"
#include "voice_config.h"
#include "voice_engine.h"
#include "weather_client.h"
#include "web_assets.h"

/**
 * @brief 通知界面"日程变了"。
 *
 * app_core 不能反向依赖 ui 组件（ui 已经依赖 app_core，再加一条就成环了），
 * 所以这里用**弱符号**：ui 组件链接进来时，它的强定义会覆盖这个空实现；
 * 单独编译 app_core（比如做单元测试）时也不会因为缺符号而链接失败。
 */
extern void ui_schedule_changed(void) __attribute__((weak));

/** 让网络任务立刻拉一次天气（同样是弱符号，理由同上）。 */
extern bool ui_request_weather_refresh(void) __attribute__((weak));

/** 秒显示开关（弱符号，避免 app_core REQUIRES ui 形成组件环）。 */
extern void ui_set_seconds_enabled(bool enabled) __attribute__((weak));
extern void ui_schedule_set_mode(int mode) __attribute__((weak));
extern int  ui_schedule_get_mode(void) __attribute__((weak));

static const char *TAG = "web";

static httpd_handle_t s_server = NULL;

#define WEB_MAX_OPEN_SOCKETS   4       /* 同时只服务几个客户端，够用且省 RAM */
#define WEB_TASK_STACK         8192
#define WEB_OTA_CHUNK          1460    /* 一次 recv 的上限，约等于一个 TCP MSS */
#define WEB_SCHED_BODY_MAX     (64 * 1024)   /* 194 条日程的 JSON 约 29KB */
#define WEB_CONFIG_BODY_MAX    4096

/* ==========================================================================
 * 管理令牌（/api/config、OTA、日程写、重启、排障接口都要它）
 *
 *   · 首次启动用 esp_random() 生成 32 字节（64 位十六进制），
 *     存默认 NVS 命名空间 "appsec"；之后每次启动直接读，不重写 NVS。
 *   · 只在**首次生成**时通过串口直接打印（printf 不经过 log_capture，
 *     所以不会出现在网页 /api/logs 里）。
 *   · 浏览器用 Authorization: Bearer <token>，令牌存 sessionStorage。
 * ========================================================================== */
#define WEB_TOKEN_BYTES        32
#define WEB_TOKEN_HEX_LEN      (WEB_TOKEN_BYTES * 2)
#define WEB_TOKEN_NVS_NS       "appsec"
#define WEB_TOKEN_NVS_KEY      "token"

static char s_admin_token[WEB_TOKEN_HEX_LEN + 1];
static bool s_admin_token_ready = false;
static bool s_admin_token_init_done = false;
static esp_err_t s_admin_token_err = ESP_ERR_INVALID_STATE;

/* URI 槽位由文件末尾 s_uris 的长度直接计算，不维护魔法数字。 */

static const char *WEEKDAY_CN[7] = { "周日", "周一", "周二", "周三", "周四", "周五", "周六" };

/* ==========================================================================
 * 小工具
 * ========================================================================== */

static esp_err_t send_json_obj(httpd_req_t *req, cJSON *root, int status)
{
    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (txt == NULL) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "json oom");
        return ESP_FAIL;
    }

    char st[32];
    if (status != 200) {
        snprintf(st, sizeof(st), "%d Error", status);
        httpd_resp_set_status(req, st);
    } else {
        httpd_resp_set_status(req, "200 OK");
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t rc = httpd_resp_send(req, txt, HTTPD_RESP_USE_STRLEN);
    cJSON_free(txt);
    return rc;
}

static esp_err_t send_err(httpd_req_t *req, int status, const char *msg)
{
    cJSON *o = cJSON_CreateObject();
    if (o == NULL) {
        return httpd_resp_send_500(req);
    }
    cJSON_AddBoolToObject(o, "ok", false);
    cJSON_AddStringToObject(o, "error", msg ? msg : "error");
    return send_json_obj(req, o, status);
}

/** 取 URL 查询参数到 buf，没有则返回 false。 */
static bool query_value(httpd_req_t *req, const char *key, char *buf, size_t cap)
{
    char q[128];
    if (httpd_req_get_url_query_len(req) <= 0 ||
        httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) {
        return false;
    }
    if (httpd_query_key_value(q, key, buf, cap) != ESP_OK) {
        return false;
    }
    return true;
}

/** 把整个请求体读进堆（优先 PSRAM）。返回 NULL 表示失败/超长/半包断开。 */
static char *read_body(httpd_req_t *req, size_t max_len, size_t *out_len)
{
    if (req == NULL || req->content_len <= 0 || (size_t)req->content_len > max_len) {
        return NULL;                    /* 0 / 超长：明确失败，不读半个包 */
    }
    const size_t want = (size_t)req->content_len;
    char *buf = heap_caps_malloc(want + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = heap_caps_malloc(want + 1, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (buf == NULL) {
        return NULL;
    }

    /* 半包/慢客户端的总预算：即使每次 recv 都返回超时，也不会把唯一的
     * httpd 任务永久占住。正常局域网内 4KB 请求远小于这个值。 */
    const int64_t deadline_us = esp_timer_get_time() + 15000 * 1000;
    size_t got = 0;
    int timeouts = 0;
    while (got < want) {
        if (esp_timer_get_time() > deadline_us) {
            ESP_LOGW(TAG, "读取请求体超时（%u/%u 字节）", (unsigned)got, (unsigned)want);
            free(buf);
            return NULL;
        }
        const int n = httpd_req_recv(req, buf + got, want - got);
        if (n == 0) {
            /* 对端关闭/半包：recv 返回 0 不是"暂时没数据"，继续循环会死等。 */
            ESP_LOGW(TAG, "请求体提前结束（%u/%u 字节）", (unsigned)got, (unsigned)want);
            free(buf);
            return NULL;
        }
        if (n < 0) {
            /* 只有 socket 超时值得重试；总次数和总时长都有上限。 */
            if (n == HTTPD_SOCK_ERR_TIMEOUT && ++timeouts < 3) {
                continue;
            }
            ESP_LOGW(TAG, "读取请求体失败: %d（%u/%u 字节）",
                     n, (unsigned)got, (unsigned)want);
            free(buf);
            return NULL;
        }
        got += (size_t)n;
    }
    buf[got] = '\0';
    if (out_len != NULL) {
        *out_len = got;
    }
    return buf;
}

static void copy_str(char *dst, size_t cap, const cJSON *obj, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsString(v) && v->valuestring != NULL) {
        (void)snprintf(dst, cap, "%s", v->valuestring);
    }
}

/* ==========================================================================
 * 管理令牌与鉴权
 * ========================================================================== */
static bool token_hex_valid(const char *s)
{
    if (s == NULL || strlen(s) != WEB_TOKEN_HEX_LEN) {
        return false;
    }
    for (size_t i = 0; i < WEB_TOKEN_HEX_LEN; i++) {
        const char c = s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

/**
 * @brief 从默认 NVS 读管理令牌；没有就生成一次。
 *
 * 只在生成新令牌时打印到串口。用 printf（stdout）而不是 ESP_LOGx：
 * log_capture 只截获 esp_log 的 vprintf，这样令牌不会进入 /api/logs。
 */
static esp_err_t admin_token_init_once(void)
{
    const esp_err_t nerr = net_config_nvs_init();
    if (nerr != ESP_OK) {
        ESP_LOGE(TAG, "管理令牌不可用：默认 NVS 初始化失败 (%s)", esp_err_to_name(nerr));
        return nerr;
    }

    nvs_handle_t h;
    esp_err_t err = nvs_open(WEB_TOKEN_NVS_NS, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "打开令牌命名空间失败: %s", esp_err_to_name(err));
        return err;
    }

    char stored[WEB_TOKEN_HEX_LEN + 1] = {0};
    size_t len = sizeof(stored);
    err = nvs_get_str(h, WEB_TOKEN_NVS_KEY, stored, &len);
    if (err == ESP_OK && len == sizeof(stored) && token_hex_valid(stored)) {
        memcpy(s_admin_token, stored, sizeof(s_admin_token));
        s_admin_token_ready = true;
        nvs_close(h);
        return ESP_OK;
    }

    /* 键不存在、长度不对或内容损坏：删除后重新生成（只发生一次）。 */
    if (err == ESP_OK || err == ESP_ERR_NVS_INVALID_LENGTH) {
        (void)nvs_erase_key(h, WEB_TOKEN_NVS_KEY);
    } else if (err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGE(TAG, "读取管理令牌失败: %s", esp_err_to_name(err));
        nvs_close(h);
        return err;
    }

    uint8_t raw[WEB_TOKEN_BYTES];
    esp_fill_random(raw, sizeof(raw));
    static const char hex[] = "0123456789abcdef";
    char fresh[WEB_TOKEN_HEX_LEN + 1];
    for (size_t i = 0; i < WEB_TOKEN_BYTES; i++) {
        fresh[i * 2] = hex[raw[i] >> 4];
        fresh[i * 2 + 1] = hex[raw[i] & 0x0F];
    }
    fresh[WEB_TOKEN_HEX_LEN] = '\0';

    err = nvs_set_str(h, WEB_TOKEN_NVS_KEY, fresh);
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "保存管理令牌失败: %s", esp_err_to_name(err));
        return err;
    }

    memcpy(s_admin_token, fresh, sizeof(s_admin_token));
    s_admin_token_ready = true;

    /* ★ 唯一一次输出令牌。printf 走 UART stdout，不经过 log_capture。 */
    printf("\n[web] Admin token (generated once, keep it secret): %s\n\n", s_admin_token);
    fflush(stdout);
    return ESP_OK;
}

/** 成功后缓存令牌；临时 NVS/内存失败允许后续请求重试。 */
static esp_err_t admin_token_init(void)
{
    static int64_t next_retry_us = 0;
    if (s_admin_token_ready) {
        return ESP_OK;
    }
    const int64_t now_us = esp_timer_get_time();
    if (s_admin_token_init_done && now_us < next_retry_us) {
        return s_admin_token_err;
    }
    s_admin_token_err = admin_token_init_once();
    s_admin_token_init_done = true;
    next_retry_us = now_us + 1000000;
    return s_admin_token_err;
}

esp_err_t web_server_admin_token(const char **token)
{
    if (token == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t err = admin_token_init();
    if (err == ESP_OK) {
        *token = s_admin_token;
    }
    return err;
}

static bool send_unauthorized(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "WWW-Authenticate", "Bearer realm=\"rlcd-admin\"");
    (void)send_err(req, 401, "需要管理令牌（Authorization: Bearer <token>）");
    return false;
}

/** Origin / Sec-Fetch-Site 检查：防跨站触发带副作用的接口。 */
static bool request_origin_ok(httpd_req_t *req)
{
    char site[32];
    const esp_err_t site_err = httpd_req_get_hdr_value_str(req, "Sec-Fetch-Site", site, sizeof(site));
    if (site_err == ESP_OK) {
        if (!sec_fetch_site_ok(site)) {
            ESP_LOGW(TAG, "拒绝跨站请求（Sec-Fetch-Site: %s）", site);
            return false;
        }
    } else if (site_err != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "拒绝异常/超长 Sec-Fetch-Site 头 (%s)", esp_err_to_name(site_err));
        return false;
    }

    char origin[160];
    const esp_err_t origin_err = httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin));
    if (origin_err == ESP_ERR_NOT_FOUND) {
        /* 非浏览器客户端（curl/脚本）通常没有 Origin；令牌仍会校验。 */
        return true;
    }
    if (origin_err != ESP_OK) {
        ESP_LOGW(TAG, "拒绝异常/超长 Origin 头 (%s)", esp_err_to_name(origin_err));
        return false;
    }

    char host[96];
    if (httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK) {
        return false;
    }
    if (!sec_origin_matches_host(origin, host)) {
        ESP_LOGW(TAG, "拒绝跨站 Origin: %s（Host: %s）", origin, host);
        return false;
    }
    return true;
}

/**
 * @brief 需要管理令牌的处理器统一入口。
 *
 * @param state_change 有副作用（配置写 / OTA / 重启 / 调试开关）时额外做
 *                     Origin / Fetch-Site 检查。
 * @return true 表示已通过，可以继续执行；false 表示已发送 401/403。
 */
static bool web_auth_guard(httpd_req_t *req, bool state_change)
{
    if (!s_admin_token_ready) {
        const esp_err_t err = admin_token_init();
        if (err != ESP_OK) {
            (void)send_err(req, 503, "管理令牌不可用（NVS 初始化失败），请查看串口日志");
            return false;
        }
    }

    char auth[128];
    if (httpd_req_get_hdr_value_str(req, "Authorization", auth, sizeof(auth)) != ESP_OK) {
        return send_unauthorized(req);
    }
    const char *p = auth;
    if (strncasecmp(p, "Bearer ", 7) != 0) {
        return send_unauthorized(req);
    }
    p += 7;
    while (*p == ' ') {
        p++;
    }
    if (!sec_token_equal(p, s_admin_token)) {
        return send_unauthorized(req);
    }

    if (state_change && !request_origin_ok(req)) {
        (void)send_err(req, 403, "拒绝跨站请求");
        return false;
    }
    return true;
}

/* ==========================================================================
 * GET /
 * ========================================================================== */
static esp_err_t h_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    httpd_resp_set_hdr(req, "Referrer-Policy", "no-referrer");
    httpd_resp_set_hdr(req, "Content-Security-Policy",
                       "default-src 'self'; script-src 'self' 'unsafe-inline'; "
                       "style-src 'self' 'unsafe-inline'; img-src 'self' data:; "
                       "connect-src 'self'; object-src 'none'; base-uri 'none'; "
                       "frame-ancestors 'none'");
    return httpd_resp_send(req, (const char *)web_index_gz, (ssize_t)web_index_gz_len);
}

static esp_err_t h_favicon(httpd_req_t *req)
{
    httpd_resp_set_status(req, "204 No Content");
    return httpd_resp_send(req, NULL, 0);
}

/** 把一条 app_svc_t 塞进 JSON（age_s 由设备算，避免浏览器和设备的时钟差）。 */
static void add_svc(cJSON *parent, const char *name, const app_svc_t *st)
{
    cJSON *o = cJSON_AddObjectToObject(parent, name);
    if (o == NULL) {
        return;
    }
    cJSON_AddBoolToObject(o, "attempted", st->attempted);
    cJSON_AddBoolToObject(o, "ok", st->ok);
    cJSON_AddNumberToObject(o, "latency_ms", st->latency_ms);
    cJSON_AddNumberToObject(o, "code", st->code);
    cJSON_AddStringToObject(o, "reason", st->reason);
    const int64_t now = (int64_t)time(NULL);
    cJSON_AddNumberToObject(o, "age_s", st->at > 0 ? (double)(now - st->at) : -1);
}

/** 为 httpd 接口分配大块临时缓冲（优先 PSRAM，失败回退 DRAM），避免挤爆 8KB 内部任务栈。 */
static void *web_alloc_scratch(size_t size)
{
    void *p = heap_caps_calloc(1, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = heap_caps_calloc(1, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    return p;
}

typedef struct {
    app_snapshot_t         snap;
    power_report_t         pr;
    sched_day_t            day;
    voice_runtime_status_t vst;
    utodo_snapshot_t       utodo;
} h_state_scratch_t;

static const char *state_reset_reason_str(void)
{
    switch (esp_reset_reason()) {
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
 * GET /api/state
 * ========================================================================== */
static esp_err_t h_state(httpd_req_t *req)
{
    h_state_scratch_t *sc = web_alloc_scratch(sizeof(*sc));
    if (sc == NULL) {
        return send_err(req, 500, "oom");
    }
    app_snapshot_t *snap = &sc->snap;
    app_state_snapshot(snap);

    /* 缓冲给足 48 字节：GCC 的 -Wformat-truncation 会按 %d 的最大可能宽度
       （11 字节）来推断，小缓冲即使实际不会溢出也会报错 */
    char tstr[48];
    char dstr[48];
    snprintf(tstr, sizeof(tstr), "%02d:%02d:%02d",
             snap->local.tm_hour, snap->local.tm_min, snap->local.tm_sec);
    snprintf(dstr, sizeof(dstr), "%04d-%02d-%02d",
             snap->local.tm_year + 1900, snap->local.tm_mon + 1, snap->local.tm_mday);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        free(sc);
        return send_err(req, 500, "oom");
    }

    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "time", tstr);
    cJSON_AddStringToObject(root, "date", dstr);
    const int wd = (snap->local.tm_wday >= 0 && snap->local.tm_wday < 7) ? snap->local.tm_wday : 0;
    cJSON_AddStringToObject(root, "weekday", WEEKDAY_CN[wd]);
    cJSON_AddNumberToObject(root, "uptime_s", (double)(esp_timer_get_time() / 1000000));
    cJSON_AddStringToObject(root, "reset_reason", state_reset_reason_str());

    cJSON *wifi = cJSON_AddObjectToObject(root, "wifi");
    cJSON_AddStringToObject(wifi, "state",
                            snap->net.wifi_state == NET_STATE_CONNECTED ? "connected" : "offline");
    cJSON_AddNumberToObject(wifi, "rssi", snap->net.rssi);
    cJSON_AddStringToObject(wifi, "ip", snap->net.ip);
    cJSON_AddStringToObject(wifi, "ssid", snap->net.ssid);
    cJSON_AddBoolToObject(wifi, "ntp", snap->net.ntp_synced);

    cJSON *ble = cJSON_AddObjectToObject(root, "ble");
    cJSON_AddBoolToObject(ble, "on", snap->net.ble_advertising);
    cJSON_AddNumberToObject(ble, "clients", snap->net.ble_clients);

    cJSON *power = cJSON_AddObjectToObject(root, "power");
    cJSON_AddNumberToObject(power, "v", snap->power.voltage);
    cJSON_AddNumberToObject(power, "pct", snap->power.percent);
    cJSON_AddBoolToObject(power, "chg", snap->power.charging);
    cJSON_AddBoolToObject(power, "valid", snap->power.valid);

    /* 手动省电状态与任务管理器数据；不再输出功耗估算。 */
    {
        sc->pr = power_model_sample();
        const power_report_t *pr = &sc->pr;
        cJSON *pwr = cJSON_AddObjectToObject(root, "pwr");
        const app_power_src_t src = power_source_get();
        cJSON_AddStringToObject(pwr, "src", (src == APP_SRC_BATTERY) ? "battery" : "usb");
        cJSON_AddBoolToObject(pwr, "save_mode", pm_ctl_power_save());
        cJSON_AddBoolToObject(pwr, "lsleep", pm_ctl_light_sleep());
        cJSON_AddBoolToObject(pwr, "wifi_duty", net_duty_enabled());
        cJSON_AddBoolToObject(pwr, "wifi_deep", net_wifi_deep_ps());
        cJSON_AddBoolToObject(pwr, "svc_ready", net_services_ready());
        {
            bool rw = false, re = false, rn = false;
            net_services_ready_debug(&rw, &re, &rn);
            cJSON_AddBoolToObject(pwr, "rdy_w", rw);
            cJSON_AddBoolToObject(pwr, "rdy_e", re);
            cJSON_AddBoolToObject(pwr, "rdy_n", rn);
        }
        cJSON_AddBoolToObject(pwr, "wifi_win", net_duty_window_open());
        cJSON_AddNumberToObject(pwr, "wifi_next_s", net_duty_next_in_s());

        /* 按任务的 CPU 占用（降序前 8 名），用来回答"CPU 花在哪" */
        cJSON *tasks = cJSON_AddArrayToObject(pwr, "tasks");
        for (int i = 0; i < pr->task_count; i++) {
            cJSON *t = cJSON_CreateObject();
            if (t == NULL) {
                continue;
            }
            cJSON_AddStringToObject(t, "n", pr->task[i].name);
            cJSON_AddNumberToObject(t, "p", pr->task[i].pct);
            cJSON_AddItemToArray(tasks, t);
        }

        /* ---- 任务管理器：双核占用 / 内存 / 栈 / 历史曲线 ---------------- */
        cJSON *tm = cJSON_AddObjectToObject(root, "tm");
        cJSON *cores = cJSON_AddArrayToObject(tm, "cores");
        {
            cJSON *c0 = cJSON_CreateObject();
            cJSON *c1 = cJSON_CreateObject();
            if (c0 != NULL && c1 != NULL) {
                cJSON_AddNumberToObject(c0, "pct", pr->idle0_pct >= 0 ? 100 - pr->idle0_pct : 0);
                cJSON_AddNumberToObject(c1, "pct", pr->idle1_pct >= 0 ? 100 - pr->idle1_pct : 0);
                cJSON_AddItemToArray(cores, c0);
                cJSON_AddItemToArray(cores, c1);
            }
        }
        cJSON *mem = cJSON_AddObjectToObject(tm, "mem");
        cJSON_AddNumberToObject(mem, "int_free_kb", pr->mem_int_free_kb);
        cJSON_AddNumberToObject(mem, "int_min_kb", pr->mem_int_min_kb);
        cJSON_AddNumberToObject(mem, "int_big_kb", pr->mem_int_big_kb);
        cJSON_AddNumberToObject(mem, "psram_free_kb", pr->mem_psram_free_kb);
        cJSON_AddNumberToObject(mem, "int_total_kb", pr->mem_int_total_kb);
        cJSON_AddNumberToObject(mem, "psram_total_kb", pr->mem_psram_total_kb);

        cJSON *lvg = cJSON_AddObjectToObject(tm, "lvgl");
        if (lvg != NULL) {
            uint32_t cc = 0, cu = 0, rc = 0, ru = 0;
            bsp_lvgl_get_call_stats(&cc, &cu);
            bsp_lvgl_get_render_stats(&rc, &ru);
            cJSON_AddNumberToObject(lvg, "calls", cc);        /* 含空转 */
            cJSON_AddNumberToObject(lvg, "call_us", cu);
            cJSON_AddNumberToObject(lvg, "renders", rc);      /* 只有真画了的 */
            cJSON_AddNumberToObject(lvg, "render_us", ru);
        }

        cJSON *tks = cJSON_AddArrayToObject(tm, "tasks");
        for (int i = 0; i < pr->task_count; i++) {
            cJSON *t = cJSON_CreateObject();
            if (t == NULL) {
                continue;
            }
            cJSON_AddStringToObject(t, "n", pr->task[i].name);
            cJSON_AddNumberToObject(t, "p", pr->task[i].pct);
            cJSON_AddNumberToObject(t, "sf", pr->task[i].stack_free);
            cJSON_AddNumberToObject(t, "st", pr->task[i].stack_total);
            cJSON_AddItemToArray(tks, t);
        }

        cJSON *hist = cJSON_AddObjectToObject(tm, "hist");
        cJSON *hc = cJSON_AddArrayToObject(hist, "cpu");
        cJSON *hc0 = cJSON_AddArrayToObject(hist, "c0");
        cJSON *hc1 = cJSON_AddArrayToObject(hist, "c1");
        cJSON *hk = cJSON_AddArrayToObject(hist, "mem");
        for (int i = 0; i < pr->hist_len; i++) {
            cJSON_AddItemToArray(hc, cJSON_CreateNumber(pr->hist_cpu[i]));
            cJSON_AddItemToArray(hc0, cJSON_CreateNumber(pr->hist_c0[i]));
            cJSON_AddItemToArray(hc1, cJSON_CreateNumber(pr->hist_c1[i]));
            cJSON_AddItemToArray(hk, cJSON_CreateNumber(pr->hist_mem_kb[i]));
        }
    }

    cJSON *indoor = cJSON_AddObjectToObject(root, "indoor");
    cJSON_AddNumberToObject(indoor, "t", snap->indoor.temp_c);
    cJSON_AddNumberToObject(indoor, "h", snap->indoor.humidity);
    cJSON_AddBoolToObject(indoor, "valid", snap->indoor.valid);

    cJSON *wx = cJSON_AddObjectToObject(root, "weather");
    cJSON_AddBoolToObject(wx, "valid", snap->weather.now.valid);
    cJSON_AddNumberToObject(wx, "temp", snap->weather.now.temp);
    cJSON_AddStringToObject(wx, "text", snap->weather.now.text);
    cJSON_AddStringToObject(wx, "city", snap->weather.city);
    cJSON_AddNumberToObject(wx, "alerts", snap->weather.alert_count);
    cJSON_AddNumberToObject(wx, "error", snap->weather.last_error);
    cJSON_AddBoolToObject(wx, "fetching", snap->weather.fetching);
    const int64_t now_s = (int64_t)time(NULL);
    cJSON_AddNumberToObject(wx, "updated_ago_s",
                            snap->weather.updated_at > 0 ? (double)(now_s - snap->weather.updated_at) : -1);

    cJSON *elec = cJSON_AddObjectToObject(root, "elec");
    cJSON_AddBoolToObject(elec, "valid", snap->elec.valid);
    cJSON_AddBoolToObject(elec, "low", snap->elec.low);
    cJSON_AddNumberToObject(elec, "balance", snap->elec.balance);
    cJSON_AddNumberToObject(elec, "usage", snap->elec.usage);
    cJSON_AddStringToObject(elec, "status", snap->elec.status);
    cJSON_AddBoolToObject(elec, "link", snap->elec.link_up);

    /* 日程计数：复用 sc->day 分别查询今天与明天，不占栈空间 */
    memset(&sc->day, 0, sizeof(sc->day));
    (void)scheduler_get_today(&sc->day);
    const uint8_t today_cnt = sc->day.count;

    memset(&sc->day, 0, sizeof(sc->day));
    (void)scheduler_get_tomorrow(&sc->day);
    const uint8_t tomorrow_cnt = sc->day.count;
    const uint8_t total = scheduler_count();

    cJSON *sc_json = cJSON_AddObjectToObject(root, "sched");
    cJSON_AddNumberToObject(sc_json, "today", today_cnt);
    cJSON_AddNumberToObject(sc_json, "tomorrow", tomorrow_cnt);
    cJSON_AddNumberToObject(sc_json, "total", total);

    cJSON *heap = cJSON_AddObjectToObject(root, "heap");
    cJSON_AddNumberToObject(heap, "internal_free",
                            (double)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(heap, "internal_min",
                            (double)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(heap, "psram_free",
                            (double)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    /* 三个外部依赖的连通性：通没通 / 多少毫秒 / 失败原因 */
    cJSON *svc = cJSON_AddObjectToObject(root, "svc");
    add_svc(svc, "weather", &snap->svc[APP_SVC_WEATHER]);
    add_svc(svc, "mqtt", &snap->svc[APP_SVC_MQTT]);
    add_svc(svc, "ntp", &snap->svc[APP_SVC_NTP]);

    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
    cJSON *ota = cJSON_AddObjectToObject(root, "ota");
    cJSON_AddStringToObject(ota, "running", run ? run->label : "?");
    cJSON_AddStringToObject(ota, "next", next ? next->label : "?");

    voice_engine_get_status(&sc->vst);
    cJSON *vo = cJSON_AddObjectToObject(root, "voice");
    cJSON_AddBoolToObject(vo, "running", sc->vst.running);
    cJSON_AddBoolToObject(vo, "sr_ready", sc->vst.sr_ready);
    cJSON_AddBoolToObject(vo, "awake", sc->vst.awake);
    cJSON_AddStringToObject(vo, "state", sc->vst.state);
    cJSON_AddStringToObject(vo, "message", sc->vst.message);
    cJSON_AddNumberToObject(vo, "turns", (double)sc->vst.turns);

    utodo_client_get_snapshot(&sc->utodo);
    cJSON *ut = cJSON_AddObjectToObject(root, "utodo");
    cJSON_AddBoolToObject(ut, "configured", sc->utodo.configured);
    cJSON_AddBoolToObject(ut, "valid", sc->utodo.valid);
    cJSON_AddBoolToObject(ut, "sse_online", sc->utodo.sse_online);
    cJSON_AddBoolToObject(ut, "schedule_synced", sc->utodo.schedule_synced);
    cJSON_AddNumberToObject(ut, "schedule_count", sc->utodo.schedule_count);
    cJSON_AddNumberToObject(ut, "total_pending", sc->utodo.total_pending);
    cJSON_AddNumberToObject(ut, "overdue", sc->utodo.overdue_count);
    cJSON_AddNumberToObject(ut, "due_today", sc->utodo.due_today_count);
    cJSON_AddNumberToObject(ut, "due_3d", sc->utodo.due_3d_count);
    cJSON_AddNumberToObject(ut, "server_rev", sc->utodo.server_rev);
    cJSON_AddStringToObject(ut, "last_err", sc->utodo.last_err);
    cJSON_AddNumberToObject(ut, "mode", ui_schedule_get_mode ? ui_schedule_get_mode() : 0);

    free(sc);
    return send_json_obj(req, root, 200);
}

/* GET /api/pmdump —— 把 PM 模式统计 + 持锁清单打进日志（网页日志里能看） */
static esp_err_t h_pmdump(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    pm_ctl_dump();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

/* GET /api/pmtest?ms=10000&core=1&busy=1 —— 手动拉高主频（DFS 观察实验）
 *   busy=1：持 CPU_MAX 锁 + 满载计算，CPU% 与主频同时上升
 *   busy=0：只持锁不干活，CPU% 几乎不变但主频立刻到 240
 */
static esp_err_t h_pmtest(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    char q[96] = {0};
    char v[12] = {0};
    int ms = 10000;         /* 默认 10 秒：够看清 1Hz 曲线上的 10 个采样点 */
    int core = 1;
    bool busy = true;

    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        if (httpd_query_key_value(q, "ms", v, sizeof(v)) == ESP_OK) {
            ms = atoi(v);
        }
        if (httpd_query_key_value(q, "core", v, sizeof(v)) == ESP_OK) {
            core = atoi(v);
        }
        if (httpd_query_key_value(q, "busy", v, sizeof(v)) == ESP_OK) {
            busy = (atoi(v) != 0);
        }
    }

    const esp_err_t err = pm_ctl_stress_start(ms, core, busy);
    char out[128];
    snprintf(out, sizeof(out),
             "{\"ok\":%s,\"ms\":%d,\"core\":%d,\"busy\":%s,\"err\":\"%s\"}",
             (err == ESP_OK) ? "true" : "false", ms, core,
             busy ? "true" : "false", esp_err_to_name(err));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

/* 一次性任务：等 6 秒让 light-sleep 有机会运行，再打 PM 统计 */
static volatile bool s_lsdump_active = false;

static void lsdump_task(void *arg)
{
    (void)arg;
    vTaskDelay(pdMS_TO_TICKS(6000));
    pm_ctl_dump();
    /* 再打一份 esp_timer 清单：light-sleep 的睡眠时长上限由"下一个闹钟"决定，
     * 如果有个 5~8ms 的定时器一直在跑，就永远睡不下去。 */
    pm_ctl_dump_timers();
    s_lsdump_active = false;
    vTaskDelete(NULL);
}

/** 单实例启动；失败时把 active 标志复位。 */
static bool lsdump_start(void)
{
    if (s_lsdump_active) {
        return false;
    }
    s_lsdump_active = true;
    if (xTaskCreate(lsdump_task, "lsdump", 3072, NULL, 3, NULL) != pdPASS) {
        s_lsdump_active = false;
        ESP_LOGE(TAG, "创建 lsdump 任务失败");
        return false;
    }
    return true;
}

extern void app_halt_tasks(bool halt);

/* GET /api/halt?on=1|0 —— 排障：挂起/恢复所有应用任务（light-sleep 实验用） */
static esp_err_t h_halt(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    char q[32] = {0};
    char v[8] = {0};
    int on = 1;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "on", v, sizeof(v)) == ESP_OK) {
        on = atoi(v);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true}");
    vTaskDelay(pdMS_TO_TICKS(100));
    app_halt_tasks(on != 0);
    return ESP_OK;
}

/* GET /api/lsleeptest?on=1 —— 一步到位：先关射频、再开 light-sleep（纯测试） */
static esp_err_t h_lsleeptest(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    char q[48] = {0};
    char v[8] = {0};
    int on = 1;
    int dfs = 0;
    int idf = 0;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        if (httpd_query_key_value(q, "on", v, sizeof(v)) == ESP_OK) {
            on = atoi(v);
        }
        if (httpd_query_key_value(q, "dfs", v, sizeof(v)) == ESP_OK) {
            dfs = atoi(v);
        }
        if (httpd_query_key_value(q, "idf", v, sizeof(v)) == ESP_OK) {
            idf = atoi(v);
        }
    }

    if (!on) {
        pm_ctl_set_light_sleep(false);
        net_wifi_power_test(true);
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":true,\"on\":0}");
    }

    /* 单实例：重复请求不能堆积多个 6 秒任务。 */
    if (s_lsdump_active) {
        return send_err(req, 409, "light-sleep 测试已在运行，请等待上一次结束");
    }
    if (!lsdump_start()) {
        return send_err(req, 500, "创建 lsdump 任务失败（内存不足）");
    }

    if (idf) {
        /* 完全按官方《Wi-Fi 场景低功耗模式》推荐配置：
         *   max_freq = 240, min_freq = XTAL(40), light_sleep_enable = true,
         *   Wi-Fi 保持连接 + MIN_MODEM（不关射频！）。
         * 文档实测该配置在 DTIM1 下平均电流 2.45mA。 */
        net_wifi_apply_official_ls();
        httpd_resp_set_type(req, "application/json");
        return httpd_resp_sendstr(req, "{\"ok\":true,\"on\":1,\"idf\":1}");
    }

    /* 非 idf 模式会先关射频，必须先把响应发出去，否则客户端收不到回包。
     * 任务已经成功创建；后面的设置都在同一个 httpd 调用里完成。 */
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"ok\":true,\"on\":1}");
    vTaskDelay(pdMS_TO_TICKS(200));
    net_wifi_power_test(false);                 /* 先关射频 */
    vTaskDelay(pdMS_TO_TICKS(500));
    if (dfs) {
        /* 对照实验：DFS 240/80 + light sleep（不走"固定 80"那条路） */
        esp_pm_config_t cfg = {
            .max_freq_mhz = 240,
            .min_freq_mhz = 80,
            .light_sleep_enable = true,
        };
        ESP_LOGW(TAG, "【实验】改用 DFS 240/80 + light-sleep: %s",
                 esp_err_to_name(esp_pm_configure(&cfg)));
    } else {
        pm_ctl_light_sleep_force(true);          /* 固定 80 + light-sleep */
    }
    return ESP_OK;
}

/* GET /api/wifi?on=0|1 —— 测试用：直接开关射频（关掉后网页不可达，靠串口或复位恢复） */
static esp_err_t h_wifi(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    char q[48] = {0};
    char v[8] = {0};
    int on = 1;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "on", v, sizeof(v)) == ESP_OK) {
        on = atoi(v);
    }
    char out[48];
    snprintf(out, sizeof(out), "{\"ok\":true,\"on\":%d}", on);
    httpd_resp_set_type(req, "application/json");
    /* 先把响应发出去再关射频，否则客户端收不到回包 */
    httpd_resp_sendstr(req, out);
    vTaskDelay(pdMS_TO_TICKS(200));
    net_wifi_power_test(on != 0);
    return ESP_OK;
}

/* GET /api/ui?sec=0|1 —— 是否显示秒（关掉后每秒不再重绘，省电模式用） */
static esp_err_t h_ui(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    char q[48] = {0};
    char v[8] = {0};
    int sec = 1;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "sec", v, sizeof(v)) == ESP_OK) {
        sec = atoi(v);
    }
    if (ui_set_seconds_enabled == NULL) {
        return send_err(req, 503, "UI 组件未链接");
    }
    ui_set_seconds_enabled(sec != 0);
    char out[64];
    snprintf(out, sizeof(out), "{\"ok\":true,\"sec\":%s}", sec ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

/* GET /api/wifiduty?wake=1：手动开一个 5 分钟窗口。
 * modem-sleep 版本不支持 period/window，收到这两个参数会明确返回 400。 */
static esp_err_t h_wifiduty(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    char q[96] = {0};
    char v[16] = {0};
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        if (httpd_query_key_value(q, "period", v, sizeof(v)) == ESP_OK ||
            httpd_query_key_value(q, "window", v, sizeof(v)) == ESP_OK) {
            return send_err(req, 400, "当前版本使用 modem sleep，不支持 period/window 参数");
        }
        if (httpd_query_key_value(q, "wake", v, sizeof(v)) == ESP_OK && atoi(v) != 0) {
            net_duty_wake(300);
        }
    }
    char out[160];
    snprintf(out, sizeof(out),
             "{\"ok\":true,\"duty\":%s,\"window\":%s,\"next_s\":%u}",
             net_duty_enabled() ? "true" : "false",
             net_duty_window_open() ? "true" : "false",
             (unsigned)net_duty_next_in_s());
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

/* GET /api/lsleep?on=0|1 —— 临时开关 light-sleep（实验用） */
static esp_err_t h_lsleep(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    char q[48] = {0};
    char v[8] = {0};
    int on = 0;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "on", v, sizeof(v)) == ESP_OK) {
        on = atoi(v);
    }
    pm_ctl_set_light_sleep(on != 0);
    char out[64];
    snprintf(out, sizeof(out), "{\"ok\":true,\"light_sleep\":%s}",
             pm_ctl_light_sleep() ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

/* GET /api/psrc?mode=0|1|2 —— 手动覆盖电源来源判断（0=自动 1=USB 2=电池） */
static esp_err_t h_psrc(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    char q[48] = {0};
    char v[8] = {0};
    int mode = 0;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "mode", v, sizeof(v)) == ESP_OK) {
        mode = atoi(v);
    }
    power_source_override(mode);
    char out[64];
    snprintf(out, sizeof(out), "{\"ok\":true,\"mode\":%d}", mode);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

/* GET /api/pmlock?on=0|1 —— 排障用：临时释放 LVGL 的高频锁，观察 DFS 能否降频 */
static esp_err_t h_pmlock(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    char q[32] = {0};
    char v[8] = {0};
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "on", v, sizeof(v)) == ESP_OK) {
        bsp_lvgl_set_pm_lock(v[0] != '0');
        ESP_LOGW(TAG, "LVGL 高频锁: %s", bsp_lvgl_pm_lock_enabled() ? "开启" : "关闭");
    }
    char out[64];
    snprintf(out, sizeof(out), "{\"ok\":true,\"enabled\":%s}",
             bsp_lvgl_pm_lock_enabled() ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

/* ==========================================================================
 * GET/POST /api/config  —  天气 / MQTT / NTP 的服务地址
 *
 * GET 必须鉴权，且**只返回秘密是否已设置**，绝不回传 Key / 密码原文。
 * POST 的秘密字段语义：
 *   · 字段省略 / 空串 / 全 '*'  -> 保持旧值
 *   · JSON null                 -> 显式清除
 *   · 其它字符串                -> 覆盖（超长直接 400，不静默截断）
 * ========================================================================== */
static esp_err_t h_config_get(httpd_req_t *req)
{
    if (!web_auth_guard(req, false)) {
        return ESP_OK;
    }

    app_config_t cur;
    (void)net_config_snapshot(&cur);   /* 未加载时返回默认值副本 */

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(root, "ok", true);

    cJSON *wx = cJSON_AddObjectToObject(root, "weather");
    cJSON_AddStringToObject(wx, "host", cur.qweather_host);
    cJSON_AddBoolToObject(wx, "key_set", cur.qweather_key[0] != '\0');
    cJSON_AddStringToObject(wx, "location", cur.qweather_loc);
    cJSON_AddStringToObject(wx, "city", cur.qweather_city);
    cJSON_AddNumberToObject(wx, "interval_min", cur.weather_interval_min);

    cJSON *mq = cJSON_AddObjectToObject(root, "mqtt");
    cJSON_AddStringToObject(mq, "host", cur.mqtt_host);
    cJSON_AddNumberToObject(mq, "port", cur.mqtt_port);
    cJSON_AddStringToObject(mq, "topic", cur.mqtt_topic);
    cJSON_AddStringToObject(mq, "command_topic", cur.mqtt_command_topic);
    cJSON_AddStringToObject(mq, "response_topic", cur.mqtt_response_topic);
    cJSON_AddNumberToObject(mq, "query_interval_min", cur.mqtt_query_interval_min);
    cJSON_AddStringToObject(mq, "user", cur.mqtt_user);
    cJSON_AddBoolToObject(mq, "pass_set", cur.mqtt_pass[0] != '\0');

    cJSON *ntp = cJSON_AddObjectToObject(root, "ntp");
    cJSON_AddStringToObject(ntp, "s1", cur.ntp1);
    cJSON_AddStringToObject(ntp, "s2", cur.ntp2);
    cJSON_AddStringToObject(ntp, "s3", cur.ntp3);

    return send_json_obj(req, root, 200);
}

/** 普通字符串字段：字段缺失保持旧值；非字符串或超长则失败。 */
static bool copy_field_checked(char *dst, size_t cap, const cJSON *obj, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (v == NULL) {
        return true;
    }
    if (!cJSON_IsString(v) || v->valuestring == NULL ||
        strlen(v->valuestring) >= cap) {
        return false;
    }
    (void)snprintf(dst, cap, "%s", v->valuestring);
    return true;
}

/** 秘密字段：返回 false 表示类型错误或超长（调用方应回 400）。 */
static bool apply_secret_field(char *dst, size_t cap, const cJSON *obj, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    const bool present = (v != NULL);
    const bool is_null = cJSON_IsNull(v);
    const char *value = cJSON_IsString(v) ? v->valuestring : NULL;

    switch (sec_secret_action(value, present, is_null, cap)) {
    case SEC_SECRET_KEEP:
        return true;
    case SEC_SECRET_CLEAR:
        memset(dst, 0, cap);
        return true;
    case SEC_SECRET_SET:
        memset(dst, 0, cap);
        (void)snprintf(dst, cap, "%s", value);
        return true;
    case SEC_SECRET_INVALID:
    default:
        return false;
    }
}

static esp_err_t h_config_post(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }

    size_t len = 0;
    char *body = read_body(req, WEB_CONFIG_BODY_MAX, &len);
    if (body == NULL) {
        return send_err(req, 400, "请求体为空、超过 4KB，或读取不完整");
    }

    cJSON *root = cJSON_ParseWithLength(body, len);
    free(body);
    if (root == NULL) {
        return send_err(req, 400, "JSON 解析失败");
    }

    /* 以当前生效配置为基础，只覆盖请求里出现的字段。
     * 快照保证 wifi 等网页不编辑的字段不会和并发保存混在一起。 */
    app_config_t cfg;
    const esp_err_t snap_err = net_config_snapshot(&cfg);
    if (snap_err != ESP_OK) {
        cJSON_Delete(root);
        return send_err(req, 503, "当前配置快照不可用，请稍后重试");
    }

    bool fields_ok = true;
    const cJSON *wx = cJSON_GetObjectItemCaseSensitive(root, "weather");
    if (cJSON_IsObject(wx)) {
        fields_ok = fields_ok &&
                    copy_field_checked(cfg.qweather_host, sizeof(cfg.qweather_host), wx, "host") &&
                    apply_secret_field(cfg.qweather_key, sizeof(cfg.qweather_key), wx, "key") &&
                    copy_field_checked(cfg.qweather_loc, sizeof(cfg.qweather_loc), wx, "location") &&
                    copy_field_checked(cfg.qweather_city, sizeof(cfg.qweather_city), wx, "city");
        const cJSON *iv = cJSON_GetObjectItemCaseSensitive(wx, "interval_min");
        if (cJSON_IsNumber(iv)) {
            int v = iv->valueint;
            cfg.weather_interval_min = (uint16_t)((v < 5) ? 5 : ((v > 360) ? 360 : v));
        }
    }

    const cJSON *mq = cJSON_GetObjectItemCaseSensitive(root, "mqtt");
    if (cJSON_IsObject(mq)) {
        fields_ok = fields_ok &&
                    copy_field_checked(cfg.mqtt_host, sizeof(cfg.mqtt_host), mq, "host") &&
                    copy_field_checked(cfg.mqtt_topic, sizeof(cfg.mqtt_topic), mq, "topic") &&
                    copy_field_checked(cfg.mqtt_command_topic, sizeof(cfg.mqtt_command_topic), mq, "command_topic") &&
                    copy_field_checked(cfg.mqtt_response_topic, sizeof(cfg.mqtt_response_topic), mq, "response_topic") &&
                    copy_field_checked(cfg.mqtt_user, sizeof(cfg.mqtt_user), mq, "user") &&
                    apply_secret_field(cfg.mqtt_pass, sizeof(cfg.mqtt_pass), mq, "pass");
        const cJSON *pt = cJSON_GetObjectItemCaseSensitive(mq, "port");
        if (cJSON_IsNumber(pt)) {
            const int v = pt->valueint;
            cfg.mqtt_port = (uint16_t)((v < 1) ? 1 : ((v > 65535) ? 65535 : v));
        }
        const cJSON *query_iv = cJSON_GetObjectItemCaseSensitive(mq, "query_interval_min");
        if (cJSON_IsNumber(query_iv) && query_iv->valueint >= 1 && query_iv->valueint <= 1440) {
            cfg.mqtt_query_interval_min = (uint16_t)query_iv->valueint;
        } else if (query_iv != NULL) {
            fields_ok = false;
        }
    }

    const cJSON *ntp = cJSON_GetObjectItemCaseSensitive(root, "ntp");
    if (cJSON_IsObject(ntp)) {
        fields_ok = fields_ok &&
                    copy_field_checked(cfg.ntp1, sizeof(cfg.ntp1), ntp, "s1") &&
                    copy_field_checked(cfg.ntp2, sizeof(cfg.ntp2), ntp, "s2") &&
                    copy_field_checked(cfg.ntp3, sizeof(cfg.ntp3), ntp, "s3");
    }
    cJSON_Delete(root);

    if (!fields_ok) {
        return send_err(req, 400, "字段类型错误或长度超过上限（秘密字段不会被截断）");
    }
    if (cfg.qweather_host[0] == '\0' || cfg.qweather_loc[0] == '\0' ||
        cfg.mqtt_host[0] == '\0' || cfg.mqtt_topic[0] == '\0' ||
        cfg.mqtt_command_topic[0] == '\0' || cfg.mqtt_response_topic[0] == '\0' ||
        cfg.mqtt_query_interval_min < 1 || cfg.mqtt_query_interval_min > 1440 ||
        cfg.ntp1[0] == '\0') {
        return send_err(req, 400, "Host、天气位置、MQTT 三个主题、查询周期和主 NTP 服务器必须有效");
    }
    if (!sec_host_is_valid(cfg.qweather_host)) {
        return send_err(req, 400, "天气 Host 非法：只允许域名（可选 https:// 前缀），"
                                  "不允许 http、路径、userinfo 或端口");
    }
    if (!sec_location_is_valid(cfg.qweather_loc)) {
        return send_err(req, 400, "天气位置必须是 LocationID 或“纬度,经度”");
    }

    const esp_err_t err = net_config_save(&cfg);
    if (err != ESP_OK) {
        return send_err(req, 500, "写入 NVS 失败（当前生效配置未改变）");
    }

    /* save 已完成 NVS 原始读回校验；这里只取已发布快照，避免 load 的默认值
     * 规范化再次改写配置。 */
    app_config_t verify;
    const esp_err_t verr = net_config_snapshot(&verify);
    const bool saved_ok = (verr == ESP_OK) && memcmp(&verify, &cfg, sizeof(cfg)) == 0;
    if (!saved_ok) {
        ESP_LOGE(TAG, "配置快照不一致（写入 %u 字节，读回 err=%s）",
                 (unsigned)sizeof(cfg), esp_err_to_name(verr));
        return send_err(req, 500, "配置已写入但发布校验失败，请重试或重启设备");
    }

    /* 立刻登记到各服务（不阻塞 httpd；重连结果通过 /api/state 的 svc 卡片查看）。 */
    const esp_err_t weather_err = weather_client_apply_config(&verify);
    if (weather_err != ESP_OK) {
        return send_err(req, 503, "配置已保存，但天气服务正忙，请稍后重试应用");
    }
    electricity_reconfigure();
    net_time_set_servers(verify.ntp1, verify.ntp2, verify.ntp3);
    if (ui_request_weather_refresh != NULL) {
        (void)ui_request_weather_refresh();     /* 让 net_task 马上拉一次 */
    }

    ESP_LOGI(TAG, "网页改配置: 天气 %s / MQTT %s:%u / NTP %s（后台重连）",
             verify.qweather_host, verify.mqtt_host,
             (unsigned)verify.mqtt_port, verify.ntp1);

    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddBoolToObject(resp, "applied", true);

    cJSON *saved = cJSON_AddObjectToObject(resp, "saved");
    cJSON_AddBoolToObject(saved, "match", true);
    cJSON_AddStringToObject(saved, "weather_host", verify.qweather_host);
    cJSON_AddStringToObject(saved, "weather_loc", verify.qweather_loc);
    cJSON_AddBoolToObject(saved, "key_set", verify.qweather_key[0] != '\0');
    cJSON_AddStringToObject(saved, "mqtt_host", verify.mqtt_host);
    cJSON_AddNumberToObject(saved, "mqtt_port", verify.mqtt_port);
    cJSON_AddBoolToObject(saved, "pass_set", verify.mqtt_pass[0] != '\0');
    cJSON_AddStringToObject(saved, "ntp1", verify.ntp1);

    return send_json_obj(req, resp, 200);
}

/* ==========================================================================
 * GET/POST /api/quota 与 POST /api/quota/refresh
 * ========================================================================== */
static esp_err_t h_quota_get(httpd_req_t *req)
{
    if (!web_auth_guard(req, false)) {
        return ESP_OK;
    }
    quota_config_t cfg;
    (void)quota_config_load(&cfg);
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "kimi_endpoint", cfg.kimi_endpoint);
    cJSON_AddBoolToObject(root, "kimi_key_set", cfg.kimi_key[0] != '\0');
    cJSON_AddStringToObject(root, "deepseek_endpoint", cfg.deepseek_endpoint);
    cJSON_AddBoolToObject(root, "deepseek_key_set", cfg.deepseek_key[0] != '\0');
    cJSON_AddNumberToObject(root, "deepseek_initial", cfg.deepseek_initial);
    cJSON_AddNumberToObject(root, "interval_min", cfg.interval_min);
    return send_json_obj(req, root, 200);
}

static esp_err_t h_quota_post(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    size_t len = 0;
    char *body = read_body(req, WEB_CONFIG_BODY_MAX, &len);
    if (body == NULL) {
        return send_err(req, 400, "请求体为空、超过 4KB，或读取不完整");
    }
    cJSON *root = cJSON_ParseWithLength(body, len);
    free(body);
    if (root == NULL) {
        return send_err(req, 400, "JSON 解析失败");
    }

    quota_config_t cfg;
    (void)quota_config_load(&cfg);
    bool ok = copy_field_checked(cfg.kimi_endpoint, sizeof(cfg.kimi_endpoint), root, "kimi_endpoint") &&
              copy_field_checked(cfg.deepseek_endpoint, sizeof(cfg.deepseek_endpoint), root, "deepseek_endpoint") &&
              apply_secret_field(cfg.kimi_key, sizeof(cfg.kimi_key), root, "kimi_key") &&
              apply_secret_field(cfg.deepseek_key, sizeof(cfg.deepseek_key), root, "deepseek_key");
    const cJSON *iv = cJSON_GetObjectItemCaseSensitive(root, "interval_min");
    if (cJSON_IsNumber(iv)) {
        if (iv->valueint < 1 || iv->valueint > 1440) {
            ok = false;
        } else {
            cfg.interval_min = (uint16_t)iv->valueint;
        }
    } else if (iv != NULL) {
        ok = false;
    }
    const cJSON *initial = cJSON_GetObjectItemCaseSensitive(root, "deepseek_initial");
    if (initial != NULL) {
        if (!cJSON_IsNumber(initial) || initial->valuedouble <= 0.0 ||
            initial->valuedouble > 1000000.0) {
            ok = false;
        } else {
            cfg.deepseek_initial = (float)initial->valuedouble;
        }
    }
    cJSON_Delete(root);
    if (!ok || !quota_config_endpoint_valid(cfg.kimi_endpoint) ||
        !quota_config_endpoint_valid(cfg.deepseek_endpoint)) {
        return send_err(req, 400, "额度配置非法：接口必须为 HTTPS，周期为 1~1440 分钟");
    }
    const esp_err_t err = quota_config_save(&cfg);
    if (err != ESP_OK) {
        return send_err(req, 500, "额度配置写入 SD 失败");
    }
    quota_client_reload();

    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddBoolToObject(resp, "kimi_key_set", cfg.kimi_key[0] != '\0');
    cJSON_AddBoolToObject(resp, "deepseek_key_set", cfg.deepseek_key[0] != '\0');
    cJSON_AddNumberToObject(resp, "interval_min", cfg.interval_min);
    return send_json_obj(req, resp, 200);
}

static esp_err_t h_quota_refresh(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    quota_client_refresh_now();
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddBoolToObject(resp, "queued", true);
    return send_json_obj(req, resp, 200);
}

/* ==========================================================================
 * GET/POST /api/utodo/config、POST /api/utodo/pair、/sync、/mode
 * ========================================================================== */
static esp_err_t h_utodo_config_get(httpd_req_t *req)
{
    if (!web_auth_guard(req, false)) {
        return ESP_OK;
    }
    utodo_config_t cfg;
    utodo_client_get_config(&cfg);
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "enabled", cfg.enabled);
    cJSON_AddStringToObject(root, "server_url", cfg.server_url);
    cJSON_AddBoolToObject(root, "token_set", cfg.token[0] != '\0');
    cJSON_AddStringToObject(root, "device_id", cfg.device_id);
    cJSON_AddNumberToObject(root, "interval_min", cfg.interval_min);
    cJSON_AddBoolToObject(root, "push_tts", cfg.push_tts_enabled);
    cJSON_AddBoolToObject(root, "schedule_sync", cfg.schedule_sync_enabled);
    cJSON_AddNumberToObject(root, "dnd_start", cfg.dnd_start_hour);
    cJSON_AddNumberToObject(root, "dnd_end", cfg.dnd_end_hour);
    return send_json_obj(req, root, 200);
}

static esp_err_t h_utodo_config_post(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    size_t len = 0;
    char *body = read_body(req, WEB_CONFIG_BODY_MAX, &len);
    if (body == NULL) {
        return send_err(req, 400, "请求体为空或超过 4KB");
    }
    cJSON *root = cJSON_ParseWithLength(body, len);
    free(body);
    if (root == NULL) {
        return send_err(req, 400, "JSON 解析失败");
    }

    utodo_config_t cfg;
    utodo_client_get_config(&cfg);
    bool ok = copy_field_checked(cfg.server_url, sizeof(cfg.server_url), root, "server_url") &&
              apply_secret_field(cfg.token, sizeof(cfg.token), root, "token");
    const cJSON *en = cJSON_GetObjectItemCaseSensitive(root, "enabled");
    if (cJSON_IsBool(en)) {
        cfg.enabled = cJSON_IsTrue(en);
    } else if (en != NULL) {
        ok = false;
    }
    const cJSON *iv = cJSON_GetObjectItemCaseSensitive(root, "interval_min");
    if (cJSON_IsNumber(iv)) {
        if (iv->valueint < 1 || iv->valueint > 120) {
            ok = false;
        } else {
            cfg.interval_min = (uint16_t)iv->valueint;
        }
    } else if (iv != NULL) {
        ok = false;
    }
    const cJSON *pt = cJSON_GetObjectItemCaseSensitive(root, "push_tts");
    if (cJSON_IsBool(pt)) {
        cfg.push_tts_enabled = cJSON_IsTrue(pt);
    } else if (pt != NULL) {
        ok = false;
    }
    const cJSON *ss = cJSON_GetObjectItemCaseSensitive(root, "schedule_sync");
    if (cJSON_IsBool(ss)) {
        cfg.schedule_sync_enabled = cJSON_IsTrue(ss);
    } else if (ss != NULL) {
        ok = false;
    }
    const cJSON *ds = cJSON_GetObjectItemCaseSensitive(root, "dnd_start");
    if (cJSON_IsNumber(ds)) {
        if (ds->valueint < 0 || ds->valueint > 23) ok = false;
        else cfg.dnd_start_hour = (uint8_t)ds->valueint;
    } else if (ds != NULL) {
        ok = false;
    }
    const cJSON *de = cJSON_GetObjectItemCaseSensitive(root, "dnd_end");
    if (cJSON_IsNumber(de)) {
        if (de->valueint < 0 || de->valueint > 23) ok = false;
        else cfg.dnd_end_hour = (uint8_t)de->valueint;
    } else if (de != NULL) {
        ok = false;
    }
    cJSON_Delete(root);

    if (!ok || (cfg.server_url[0] != '\0' && !utodo_client_url_valid(cfg.server_url))) {
        return send_err(req, 400, "云待办配置非法：地址须以 http:// 或 https:// 开头，周期 1~120 分钟");
    }
    if (utodo_client_save_config(&cfg) != ESP_OK) {
        return send_err(req, 500, "保存云待办配置失败");
    }
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddBoolToObject(resp, "enabled", cfg.enabled);
    cJSON_AddBoolToObject(resp, "token_set", cfg.token[0] != '\0');
    cJSON_AddStringToObject(resp, "device_id", cfg.device_id);
    return send_json_obj(req, resp, 200);
}

static esp_err_t h_utodo_pair_post(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    size_t len = 0;
    char *body = read_body(req, 1024, &len);
    if (body == NULL) {
        return send_err(req, 400, "请求体无效");
    }
    cJSON *root = cJSON_ParseWithLength(body, len);
    free(body);
    if (root == NULL) {
        return send_err(req, 400, "JSON 解析失败");
    }
    char url[UTODO_URL_LEN] = { 0 };
    char code[96] = { 0 };
    const cJSON *ju = cJSON_GetObjectItemCaseSensitive(root, "server_url");
    const cJSON *jc = cJSON_GetObjectItemCaseSensitive(root, "pair_code");
    if (cJSON_IsString(ju)) (void)strlcpy(url, ju->valuestring, sizeof(url));
    if (cJSON_IsString(jc)) (void)strlcpy(code, jc->valuestring, sizeof(code));
    cJSON_Delete(root);

    char err_msg[64] = { 0 };
    if (utodo_client_pair(url, code, err_msg, sizeof(err_msg)) != ESP_OK) {
        return send_err(req, 400, err_msg[0] ? err_msg : "配对失败");
    }
    utodo_config_t cfg;
    utodo_client_get_config(&cfg);
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "device_id", cfg.device_id);
    cJSON_AddBoolToObject(resp, "token_set", cfg.token[0] != '\0');
    return send_json_obj(req, resp, 200);
}

static esp_err_t h_utodo_sync_post(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    char err_msg[64] = { 0 };
    if (utodo_client_sync_now(err_msg, sizeof(err_msg)) != ESP_OK) {
        return send_err(req, 502, err_msg[0] ? err_msg : "同步失败");
    }
    utodo_config_t cfg;
    utodo_client_get_config(&cfg);
    if (cfg.schedule_sync_enabled) {
        (void)utodo_client_sync_schedule_now(NULL, 0);
    }
    utodo_snapshot_t *snap = web_alloc_scratch(sizeof(utodo_snapshot_t));
    if (snap == NULL) {
        return send_err(req, 500, "oom");
    }
    utodo_client_get_snapshot(snap);
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        free(snap);
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddNumberToObject(resp, "total_pending", snap->total_pending);
    cJSON_AddNumberToObject(resp, "overdue", snap->overdue_count);
    cJSON_AddNumberToObject(resp, "due_today", snap->due_today_count);
    cJSON_AddNumberToObject(resp, "schedule_count", snap->schedule_count);
    cJSON_AddNumberToObject(resp, "server_rev", snap->server_rev);
    free(snap);
    return send_json_obj(req, resp, 200);
}

static esp_err_t h_utodo_mode_post(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    size_t len = 0;
    char *body = read_body(req, 256, &len);
    int mode = -1;
    if (body != NULL) {
        cJSON *root = cJSON_ParseWithLength(body, len);
        free(body);
        if (root != NULL) {
            const cJSON *jm = cJSON_GetObjectItemCaseSensitive(root, "mode");
            if (cJSON_IsNumber(jm)) {
                mode = jm->valueint;
            } else if (cJSON_IsString(jm)) {
                if (strcmp(jm->valuestring, "agenda") == 0) mode = 0;
                else if (strcmp(jm->valuestring, "todo") == 0) mode = 1;
                else if (strcmp(jm->valuestring, "month") == 0) mode = 2;
            }
            cJSON_Delete(root);
        }
    }
    if (mode < 0 || mode > 2) {
        const int cur = ui_schedule_get_mode ? ui_schedule_get_mode() : 0;
        mode = (cur + 1) % 3;
    }
    if (ui_schedule_set_mode != NULL) {
        ui_schedule_set_mode(mode);
    }
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddNumberToObject(resp, "mode", mode);
    return send_json_obj(req, resp, 200);
}

static esp_err_t h_utodo_test_push_post(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    char title[UTODO_ALERT_TITLE_LEN] = "云推送测试";
    char text[UTODO_ALERT_BODY_LEN] = "弹窗提醒与语音播报联调正常";
    size_t len = 0;
    char *body = read_body(req, 512, &len);
    if (body != NULL) {
        cJSON *root = cJSON_ParseWithLength(body, len);
        free(body);
        if (root != NULL) {
            const cJSON *jt = cJSON_GetObjectItemCaseSensitive(root, "title");
            const cJSON *jb = cJSON_GetObjectItemCaseSensitive(root, "body");
            if (cJSON_IsString(jt) && jt->valuestring[0]) (void)strlcpy(title, jt->valuestring, sizeof(title));
            if (cJSON_IsString(jb) && jb->valuestring[0]) (void)strlcpy(text, jb->valuestring, sizeof(text));
            cJSON_Delete(root);
        }
    }
    utodo_client_trigger_test_push(title, text);
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    return send_json_obj(req, resp, 200);
}

/* ==========================================================================
 * GET/POST /api/proactive/config、POST /api/proactive/brief
 * ========================================================================== */
static esp_err_t h_proactive_config_get(httpd_req_t *req)
{
    if (!web_auth_guard(req, false)) {
        return ESP_OK;
    }
    proactive_config_t cfg;
    proactive_status_t st;
    proactive_alert_get_config(&cfg);
    proactive_alert_get_status(&st);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "morning_enabled", cfg.morning_enabled);
    cJSON_AddNumberToObject(root, "morning_hour", cfg.morning_hour);
    cJSON_AddNumberToObject(root, "morning_min", cfg.morning_min);
    cJSON_AddBoolToObject(root, "evening_enabled", cfg.evening_enabled);
    cJSON_AddNumberToObject(root, "evening_hour", cfg.evening_hour);
    cJSON_AddNumberToObject(root, "evening_min", cfg.evening_min);
    cJSON_AddBoolToObject(root, "alert_weather", cfg.alert_weather);
    cJSON_AddBoolToObject(root, "alert_elec", cfg.alert_elec);
    cJSON_AddNumberToObject(root, "elec_low_kwh", cfg.elec_low_kwh);
    cJSON_AddBoolToObject(root, "alert_battery", cfg.alert_battery);
    cJSON_AddNumberToObject(root, "battery_low_pct", cfg.battery_low_pct);
    cJSON_AddBoolToObject(root, "alert_indoor", cfg.alert_indoor);
    cJSON_AddBoolToObject(root, "tts_enabled", cfg.tts_enabled);
    cJSON_AddNumberToObject(root, "dnd_start", cfg.dnd_start_hour);
    cJSON_AddNumberToObject(root, "dnd_end", cfg.dnd_end_hour);

    cJSON *rt = cJSON_AddObjectToObject(root, "runtime");
    cJSON_AddBoolToObject(rt, "morning_done", st.morning_done_today);
    cJSON_AddBoolToObject(rt, "evening_done", st.evening_done_today);
    cJSON_AddNumberToObject(rt, "alerts_today", st.alerts_today);
    cJSON_AddNumberToObject(rt, "last_brief_at", (double)st.last_brief_at);
    cJSON_AddNumberToObject(rt, "last_alert_at", (double)st.last_alert_at);
    cJSON_AddStringToObject(rt, "last_brief_text", st.last_brief_text);
    cJSON_AddStringToObject(rt, "last_alert_text", st.last_alert_text);
    return send_json_obj(req, root, 200);
}

static esp_err_t h_proactive_config_post(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    size_t len = 0;
    char *body = read_body(req, 1024, &len);
    if (body == NULL) {
        return send_err(req, 400, "请求体为空或过大");
    }
    cJSON *root = cJSON_ParseWithLength(body, len);
    free(body);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return send_err(req, 400, "无效 JSON");
    }

    proactive_config_t cfg;
    proactive_alert_get_config(&cfg);

    const cJSON *j = NULL;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "morning_enabled")) && cJSON_IsBool(j)) cfg.morning_enabled = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "morning_hour")) && cJSON_IsNumber(j))   cfg.morning_hour = (uint8_t)j->valueint;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "morning_min")) && cJSON_IsNumber(j))    cfg.morning_min = (uint8_t)j->valueint;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "evening_enabled")) && cJSON_IsBool(j)) cfg.evening_enabled = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "evening_hour")) && cJSON_IsNumber(j))   cfg.evening_hour = (uint8_t)j->valueint;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "evening_min")) && cJSON_IsNumber(j))    cfg.evening_min = (uint8_t)j->valueint;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "alert_weather")) && cJSON_IsBool(j))   cfg.alert_weather = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "alert_elec")) && cJSON_IsBool(j))      cfg.alert_elec = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "elec_low_kwh")) && cJSON_IsNumber(j))  cfg.elec_low_kwh = (uint16_t)(j->valueint < 0 ? 0 : j->valueint);
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "alert_battery")) && cJSON_IsBool(j))   cfg.alert_battery = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "battery_low_pct")) && cJSON_IsNumber(j)) cfg.battery_low_pct = (uint8_t)j->valueint;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "alert_indoor")) && cJSON_IsBool(j))    cfg.alert_indoor = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "tts_enabled")) && cJSON_IsBool(j))     cfg.tts_enabled = cJSON_IsTrue(j);
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "dnd_start")) && cJSON_IsNumber(j))     cfg.dnd_start_hour = (uint8_t)j->valueint;
    if ((j = cJSON_GetObjectItemCaseSensitive(root, "dnd_end")) && cJSON_IsNumber(j))       cfg.dnd_end_hour = (uint8_t)j->valueint;
    cJSON_Delete(root);

    const esp_err_t err = proactive_alert_save_config(&cfg);
    if (err != ESP_OK) {
        return send_err(req, 500, "保存主动简报配置失败");
    }
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    return send_json_obj(req, resp, 200);
}

static esp_err_t h_proactive_brief_post(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    char kind_str[24] = "auto";
    size_t len = 0;
    char *body = read_body(req, 256, &len);
    if (body != NULL) {
        cJSON *root = cJSON_ParseWithLength(body, len);
        free(body);
        if (root != NULL) {
            const cJSON *jk = cJSON_GetObjectItemCaseSensitive(root, "kind");
            if (cJSON_IsString(jk) && jk->valuestring[0]) {
                (void)strlcpy(kind_str, jk->valuestring, sizeof(kind_str));
            }
            cJSON_Delete(root);
        }
    }

    char *spoken = heap_caps_calloc(1, PROACTIVE_TEXT_LEN, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (spoken == NULL) {
        return send_err(req, 500, "oom");
    }

    esp_err_t err = ESP_OK;
    if (strcmp(kind_str, "test_alert") == 0) {
        err = proactive_alert_trigger_test_alert(spoken, PROACTIVE_TEXT_LEN);
    } else {
        proactive_brief_kind_t k = PROACTIVE_BRIEF_AUTO;
        if (strcmp(kind_str, "morning") == 0) k = PROACTIVE_BRIEF_MORNING;
        else if (strcmp(kind_str, "evening") == 0) k = PROACTIVE_BRIEF_EVENING;
        err = proactive_alert_trigger_brief(k, true, spoken, PROACTIVE_TEXT_LEN);
    }

    if (err != ESP_OK) {
        heap_caps_free(spoken);
        return send_err(req, 503, "时间尚未同步或模块未就绪");
    }

    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        heap_caps_free(spoken);
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "kind", kind_str);
    cJSON_AddStringToObject(resp, "text", spoken);
    heap_caps_free(spoken);
    return send_json_obj(req, resp, 200);
}

/* ==========================================================================
 * GET/POST /api/voice/config、POST /api/voice/clear、POST /api/voice/test_wake
 * ========================================================================== */
static esp_err_t h_voice_config_get(httpd_req_t *req)
{
    if (!web_auth_guard(req, false)) {
        return ESP_OK;
    }
    typedef struct {
        voice_config_t         cfg;
        voice_runtime_status_t vst;
        char                   resolved_key[VOICE_KEY_LEN];
    } h_voice_get_scratch_t;
    h_voice_get_scratch_t *sc = web_alloc_scratch(sizeof(*sc));
    if (sc == NULL) {
        return send_err(req, 500, "oom");
    }
    (void)voice_config_load(&sc->cfg);
    const bool has_key = voice_config_resolve_api_key(&sc->cfg, sc->resolved_key, sizeof(sc->resolved_key));
    voice_engine_get_status(&sc->vst);

    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        free(sc);
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "enabled", sc->cfg.enabled);
    cJSON_AddStringToObject(root, "wake_mode", sc->cfg.wake_mode);
    cJSON_AddStringToObject(root, "asr_endpoint", sc->cfg.asr_endpoint);
    cJSON_AddStringToObject(root, "chat_endpoint", sc->cfg.chat_endpoint);
    cJSON_AddStringToObject(root, "chat_model", sc->cfg.chat_model);
    cJSON_AddBoolToObject(root, "api_key_set", has_key);
    cJSON_AddBoolToObject(root, "api_key_dedicated", sc->cfg.api_key[0] != '\0');
    cJSON_AddBoolToObject(root, "web_search", sc->cfg.web_search);
    cJSON_AddBoolToObject(root, "thinking", sc->cfg.thinking);
    cJSON_AddBoolToObject(root, "continuous", sc->cfg.continuous);
    cJSON_AddStringToObject(root, "tts_endpoint", sc->cfg.tts_endpoint);
    cJSON_AddBoolToObject(root, "tts_key_set", sc->cfg.tts_key[0] != '\0');
    cJSON_AddStringToObject(root, "tts_model", sc->cfg.tts_model);
    cJSON_AddStringToObject(root, "tts_voice", sc->cfg.tts_voice);
    cJSON_AddNumberToObject(root, "volume", sc->cfg.volume);

    cJSON *rt = cJSON_AddObjectToObject(root, "runtime");
    cJSON_AddBoolToObject(rt, "running", sc->vst.running);
    cJSON_AddBoolToObject(rt, "sr_ready", sc->vst.sr_ready);
    cJSON_AddBoolToObject(rt, "awake", sc->vst.awake);
    cJSON_AddStringToObject(rt, "state", sc->vst.state);
    cJSON_AddStringToObject(rt, "message", sc->vst.message);
    cJSON_AddStringToObject(rt, "last_transcript", sc->vst.last_transcript);
    cJSON_AddStringToObject(rt, "last_reply", sc->vst.last_reply);
    cJSON_AddNumberToObject(rt, "turns", (double)sc->vst.turns);
    free(sc);
    return send_json_obj(req, root, 200);
}

static bool apply_bool_field(bool *dst, const cJSON *obj, const char *key)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (v == NULL) {
        return true;
    }
    if (!cJSON_IsBool(v)) {
        return false;
    }
    *dst = cJSON_IsTrue(v);
    return true;
}

static esp_err_t h_voice_config_post(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    size_t len = 0;
    char *body = read_body(req, WEB_CONFIG_BODY_MAX, &len);
    if (body == NULL) {
        return send_err(req, 400, "请求体为空、超过 4KB，或读取不完整");
    }
    cJSON *root = cJSON_ParseWithLength(body, len);
    free(body);
    if (root == NULL) {
        return send_err(req, 400, "JSON 解析失败");
    }

    voice_config_t cfg;
    (void)voice_config_load(&cfg);
    bool ok = apply_bool_field(&cfg.enabled, root, "enabled") &&
              apply_bool_field(&cfg.web_search, root, "web_search") &&
              apply_bool_field(&cfg.thinking, root, "thinking") &&
              apply_bool_field(&cfg.continuous, root, "continuous") &&
              copy_field_checked(cfg.wake_mode, sizeof(cfg.wake_mode), root, "wake_mode") &&
              copy_field_checked(cfg.asr_endpoint, sizeof(cfg.asr_endpoint), root, "asr_endpoint") &&
              copy_field_checked(cfg.chat_endpoint, sizeof(cfg.chat_endpoint), root, "chat_endpoint") &&
              copy_field_checked(cfg.chat_model, sizeof(cfg.chat_model), root, "chat_model") &&
              copy_field_checked(cfg.tts_endpoint, sizeof(cfg.tts_endpoint), root, "tts_endpoint") &&
              copy_field_checked(cfg.tts_model, sizeof(cfg.tts_model), root, "tts_model") &&
              copy_field_checked(cfg.tts_voice, sizeof(cfg.tts_voice), root, "tts_voice") &&
              apply_secret_field(cfg.api_key, sizeof(cfg.api_key), root, "api_key") &&
              apply_secret_field(cfg.tts_key, sizeof(cfg.tts_key), root, "tts_key");

    const cJSON *vol = cJSON_GetObjectItemCaseSensitive(root, "volume");
    if (vol != NULL) {
        if (!cJSON_IsNumber(vol) || vol->valueint < 0 || vol->valueint > 100) {
            ok = false;
        } else {
            cfg.volume = (uint8_t)vol->valueint;
        }
    }
    cJSON_Delete(root);

    if (!ok ||
        !voice_config_wake_mode_valid(cfg.wake_mode) ||
        !voice_config_https_url_valid(cfg.asr_endpoint, false) ||
        !voice_config_https_url_valid(cfg.chat_endpoint, false) ||
        !voice_config_https_url_valid(cfg.tts_endpoint, true) ||
        cfg.chat_model[0] == '\0') {
        return send_err(req, 400, "板端语音配置非法：接口必须为 HTTPS，wake_mode 仅支持 esp_sr/asr_wake，音量 0~100");
    }

    if (voice_config_save(&cfg) != ESP_OK) {
        return send_err(req, 500, "板端语音配置写入 SD 失败");
    }
    voice_engine_reload_config();

    char resolved_key[VOICE_KEY_LEN];
    const bool has_key = voice_config_resolve_api_key(&cfg, resolved_key, sizeof(resolved_key));
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddBoolToObject(resp, "enabled", cfg.enabled);
    cJSON_AddBoolToObject(resp, "api_key_set", has_key);
    cJSON_AddBoolToObject(resp, "tts_key_set", cfg.tts_key[0] != '\0');
    cJSON_AddStringToObject(resp, "wake_mode", cfg.wake_mode);
    cJSON_AddNumberToObject(resp, "volume", cfg.volume);
    return send_json_obj(req, resp, 200);
}

static esp_err_t h_voice_clear_post(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    voice_engine_clear_history();
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    return send_json_obj(req, resp, 200);
}

static esp_err_t h_voice_test_wake_post(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    const bool played = voice_engine_test_wake();
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", played);
    return send_json_obj(req, resp, played ? 200 : 409);
}

static esp_err_t h_weather_test_alert_post(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    bool clear_only = false;
    if (req->content_len > 0 && req->content_len <= 512) {
        size_t blen = 0;
        char *body = read_body(req, 512, &blen);
        if (body != NULL) {
            cJSON *root = cJSON_ParseWithLength(body, blen);
            free(body);
            if (root != NULL) {
                const cJSON *cl = cJSON_GetObjectItemCaseSensitive(root, "clear");
                if (cJSON_IsBool(cl) && cJSON_IsTrue(cl)) {
                    clear_only = true;
                }
                cJSON_Delete(root);
            }
        }
    }

    if (!app_state_lock(500)) {
        return send_err(req, 503, "busy");
    }
    app_snapshot_t *st = app_state_raw();
    memset(st->weather.alerts, 0, sizeof(st->weather.alerts));
    if (clear_only) {
        st->weather.alert_count = 0;
    } else {
        st->weather.alerts[0].active = true;
        (void)snprintf(st->weather.alerts[0].type, sizeof(st->weather.alerts[0].type), "暴雨");
        (void)snprintf(st->weather.alerts[0].color, sizeof(st->weather.alerts[0].color), "yellow");
        (void)snprintf(st->weather.alerts[0].title, sizeof(st->weather.alerts[0].title), "气象台发布暴雨黄色预警信号");
        st->weather.alerts[1].active = true;
        (void)snprintf(st->weather.alerts[1].type, sizeof(st->weather.alerts[1].type), "海上雷雨大风");
        (void)snprintf(st->weather.alerts[1].color, sizeof(st->weather.alerts[1].color), "yellow");
        (void)snprintf(st->weather.alerts[1].title, sizeof(st->weather.alerts[1].title), "气象台发布海上雷雨大风黄色预警信号");
        st->weather.alert_count = 2;
    }
    st->prefs.redraw_serial++;
    const uint8_t count = st->weather.alert_count;
    app_state_unlock();

    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddNumberToObject(resp, "alerts", count);
    return send_json_obj(req, resp, 200);
}

/* ==========================================================================
 * GET /api/logs
 * ========================================================================== */
static esp_err_t h_logs(httpd_req_t *req)
{
    if (!web_auth_guard(req, false)) {
        return ESP_OK;
    }
    size_t tail = 8192;
    char qv[16];
    if (query_value(req, "tail", qv, sizeof(qv))) {
        const long v = strtol(qv, NULL, 10);
        if (v > 0 && v <= 32768) {
            tail = (size_t)v;
        }
    }

    char *buf = heap_caps_malloc(tail + 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = heap_caps_malloc(tail + 2, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (buf == NULL) {
        return send_err(req, 500, "oom");
    }

    const size_t n = log_capture_tail(buf, tail + 1);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t rc = httpd_resp_send(req, buf, (ssize_t)n);
    free(buf);
    return rc;
}

/* ==========================================================================
 * GET /api/sched  —  all=1 导出全部 / date=YYYY-MM-DD / 默认今天
 * ========================================================================== */
static void add_event_json(cJSON *arr, const sched_event_t *ev)
{
    cJSON *o = cJSON_CreateObject();
    if (o == NULL) {
        return;
    }
    cJSON_AddNumberToObject(o, "id", ev->id);
    cJSON_AddStringToObject(o, "date", ev->date);
    cJSON_AddStringToObject(o, "start", ev->start);
    cJSON_AddStringToObject(o, "end", ev->end);
    cJSON_AddStringToObject(o, "title", ev->title);
    cJSON_AddStringToObject(o, "location", ev->location);
    cJSON_AddBoolToObject(o, "all_day", ev->all_day);
    cJSON_AddItemToArray(arr, o);
}

static esp_err_t h_sched_get(httpd_req_t *req)
{
    if (!web_auth_guard(req, false)) {
        return ESP_OK;
    }
    char qv[16];
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON *arr = cJSON_AddArrayToObject(root, "items");

    if (query_value(req, "all", qv, sizeof(qv)) && qv[0] == '1') {
        /* 200 条 × 约 100 字节 = 20KB，放 PSRAM */
        sched_event_t *all = heap_caps_malloc(sizeof(sched_event_t) * SCHED_MAX_EVENTS,
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (all == NULL) {
            cJSON_Delete(root);
            return send_err(req, 500, "oom");
        }
        uint8_t cnt = 0;
        if (scheduler_list_all(all, SCHED_MAX_EVENTS, &cnt) == ESP_OK) {
            for (uint8_t i = 0; i < cnt; i++) {
                add_event_json(arr, &all[i]);
            }
        }
        free(all);
        cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
        return send_json_obj(req, root, 200);
    }

    char date[12];
    if (!query_value(req, "date", date, sizeof(date))) {
        const time_t now = time(NULL);
        struct tm local = {0};
        localtime_r(&now, &local);
        char tmp[48];                    /* 同上：避开 -Wformat-truncation */
        snprintf(tmp, sizeof(tmp), "%04d-%02d-%02d",
                 local.tm_year + 1900, local.tm_mon + 1, local.tm_mday);
        (void)strlcpy(date, tmp, sizeof(date));
    }

    sched_day_t *day = web_alloc_scratch(sizeof(*day));
    if (day == NULL) {
        cJSON_Delete(root);
        return send_err(req, 500, "oom");
    }
    if (scheduler_get_day(date, day) == ESP_OK) {
        for (uint8_t i = 0; i < day->count; i++) {
            add_event_json(arr, &day->items[i]);
        }
    }
    free(day);
    cJSON_AddStringToObject(root, "date", date);
    cJSON_AddNumberToObject(root, "count", cJSON_GetArraySize(arr));
    return send_json_obj(req, root, 200);
}

/* ==========================================================================
 * POST /api/sched  —  {"mode":"replace"|"append","items":[...]}
 * ========================================================================== */
static esp_err_t h_sched_post(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    size_t len = 0;
    char *body = read_body(req, WEB_SCHED_BODY_MAX, &len);
    if (body == NULL) {
        return send_err(req, 400, "请求体缺失或超过 64KB");
    }

    cJSON *root = cJSON_ParseWithLength(body, len);
    free(body);
    if (root == NULL) {
        return send_err(req, 400, "JSON 解析失败");
    }

    const cJSON *mode = cJSON_GetObjectItemCaseSensitive(root, "mode");
    if (!cJSON_IsString(mode) || mode->valuestring == NULL ||
        (strcmp(mode->valuestring, "replace") != 0 && strcmp(mode->valuestring, "append") != 0)) {
        cJSON_Delete(root);
        return send_err(req, 400, "mode 必须是 replace 或 append");
    }
    const bool replace = strcmp(mode->valuestring, "replace") == 0;

    const cJSON *items = cJSON_GetObjectItemCaseSensitive(root, "items");
    if (!cJSON_IsArray(items)) {
        cJSON_Delete(root);
        return send_err(req, 400, "缺少 items 数组");
    }

    const int n = cJSON_GetArraySize(items);
    if (n < 0) {
        cJSON_Delete(root);
        return send_err(req, 400, "items 数组无效");
    }
    if (n > SCHED_MAX_EVENTS) {
        cJSON_Delete(root);
        char msg[96];
        snprintf(msg, sizeof(msg), "日程最多 %d 条，本次提交 %d 条",
                 SCHED_MAX_EVENTS, n);
        return send_err(req, 400, msg);
    }

    sched_event_t *arr = NULL;
    if (replace && n > 0) {
        arr = heap_caps_malloc((size_t)n * sizeof(sched_event_t),
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (arr == NULL) {
            arr = heap_caps_malloc((size_t)n * sizeof(sched_event_t),
                                   MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
        if (arr == NULL) {
            cJSON_Delete(root);
            return send_err(req, 500, "内存不足，未修改日程");
        }
    }

    int written = 0;
    int failed = 0;
    const cJSON *it = NULL;
    int idx = 0;
    cJSON_ArrayForEach(it, items) {
        sched_event_t ev;
        memset(&ev, 0, sizeof(ev));
        copy_str(ev.date, sizeof(ev.date), it, "date");
        copy_str(ev.start, sizeof(ev.start), it, "start");
        copy_str(ev.end, sizeof(ev.end), it, "end");
        copy_str(ev.title, sizeof(ev.title), it, "title");
        copy_str(ev.location, sizeof(ev.location), it, "location");
        const cJSON *ad = cJSON_GetObjectItemCaseSensitive(it, "all_day");
        ev.all_day = cJSON_IsTrue(ad);
        const cJSON *rm = cJSON_GetObjectItemCaseSensitive(it, "remind_min");
        ev.remind_min = cJSON_IsNumber(rm) ? (uint8_t)rm->valueint : 0;
        const cJSON *jid = cJSON_GetObjectItemCaseSensitive(it, "id");
        if (cJSON_IsNumber(jid) && jid->valueint > 0 && jid->valueint <= 65535) {
            ev.id = (uint16_t)jid->valueint;
        }

        if (replace) {
            arr[idx++] = ev;
            continue;
        }

        /* 追加模式：保持现有单条 API 的语义；带 id 且存在则更新，
         * id 不存在时退回“新增”，避免从别的设备导入时整批失败。 */
        if (ev.date[0] == '\0' || ev.title[0] == '\0') {
            failed++;
            continue;
        }
        esp_err_t uerr = scheduler_upsert(&ev);
        if (uerr == ESP_ERR_NOT_FOUND && ev.id != 0) {
            ev.id = 0;
            uerr = scheduler_upsert(&ev);
        }
        if (uerr == ESP_OK) {
            written++;
        } else {
            failed++;
        }
    }

    esp_err_t rerr = ESP_OK;
    size_t bad_index = (size_t)-1;
    if (replace) {
        size_t out_n = 0;
        rerr = scheduler_replace_all(arr, (size_t)n, &out_n, &bad_index);
        if (rerr == ESP_OK) {
            written = (int)out_n;
        } else {
            written = 0;
            failed = n;
        }
    }
    free(arr);
    cJSON_Delete(root);

    const uint8_t total = scheduler_count();

    if (rerr != ESP_OK) {
        char msg[128];
        int status = 500;
        if (rerr == ESP_ERR_INVALID_ARG) {
            status = 400;
            if (bad_index != (size_t)-1) {
                snprintf(msg, sizeof(msg),
                         "第 %u 条日程校验失败（日期/标题/时间不合法），旧日程未修改",
                         (unsigned)bad_index + 1);
            } else {
                snprintf(msg, sizeof(msg), "日程参数非法，旧日程未修改");
            }
        } else if (rerr == ESP_ERR_INVALID_SIZE) {
            status = 400;
            snprintf(msg, sizeof(msg), "日程超过 %d 条上限，旧日程未修改",
                     SCHED_MAX_EVENTS);
        } else if (rerr == ESP_ERR_NO_MEM) {
            snprintf(msg, sizeof(msg), "内存不足，旧日程未修改");
        } else {
            snprintf(msg, sizeof(msg), "写入 NVS 失败（%s），旧日程未修改",
                     esp_err_to_name(rerr));
        }
        ESP_LOGW(TAG, "网页导入日程失败: %s", msg);
        return send_err(req, status, msg);
    }

    if ((replace || written > 0) && ui_schedule_changed != NULL) {
        ui_schedule_changed();      /* replace 清空时也要刷新右栏 */
    }
    ESP_LOGI(TAG, "网页导入日程：%s 写入 %d 条，失败 %d 条，现有 %u 条",
             replace ? "覆盖" : "追加", written, failed, (unsigned)total);

    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", failed == 0);
    cJSON_AddNumberToObject(resp, "written", written);
    cJSON_AddNumberToObject(resp, "failed", failed);
    cJSON_AddNumberToObject(resp, "total", total);
    if (failed > 0) {
        cJSON_AddStringToObject(resp, "error", "部分日程写入失败（见 written/failed）");
    }
    return send_json_obj(req, resp, failed == 0 ? 200 : 400);
}

/* ==========================================================================
 * POST /api/host/status — 上位机增量状态推送
 * ========================================================================== */
static bool host_session_valid(const char *s)
{
    if (s == NULL || strlen(s) != HOST_SESSION_LEN - 1) {
        return false;
    }
    for (size_t i = 0; i < HOST_SESSION_LEN - 1; i++) {
        if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) {
            return false;
        }
    }
    return true;
}

static bool host_patch_percent(const cJSON *obj, const char *key, bool *valid, float *value)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (v == NULL) {
        return true;
    }
    if (cJSON_IsNull(v)) {
        *valid = false;
        *value = 0.0f;
        return true;
    }
    if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) ||
        v->valuedouble < 0.0 || v->valuedouble > 100.0) {
        return false;
    }
    *valid = true;
    *value = (float)v->valuedouble;
    return true;
}

static bool host_patch_nonneg_float(const cJSON *obj, const char *key, bool *valid, float *value)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (v == NULL) {
        return true;
    }
    if (cJSON_IsNull(v)) {
        *valid = false;
        *value = 0.0f;
        return true;
    }
    if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) ||
        v->valuedouble < 0.0 || v->valuedouble > 1e9) {
        return false;
    }
    *valid = true;
    *value = (float)v->valuedouble;
    return true;
}

static bool host_patch_provider(const cJSON *providers, const char *key,
                                app_host_provider_t *provider)
{
    const cJSON *obj = cJSON_GetObjectItemCaseSensitive(providers, key);
    if (obj == NULL) {
        return true;
    }
    if (cJSON_IsNull(obj)) {
        memset(provider, 0, sizeof(*provider));
        return true;
    }
    if (!cJSON_IsObject(obj)) {
        return false;
    }

    bool ratio_dirty = false;
    const cJSON *remaining = cJSON_GetObjectItemCaseSensitive(obj, "remaining");
    if (cJSON_IsNull(remaining)) {
        provider->known = false;
        provider->remaining = 0.0f;
        ratio_dirty = true;
    } else if (remaining != NULL) {
        if (!cJSON_IsNumber(remaining) || !isfinite(remaining->valuedouble) ||
            remaining->valuedouble < 0.0 || remaining->valuedouble > 1e12) {
            return false;
        }
        provider->known = true;
        provider->remaining = (float)remaining->valuedouble;
        ratio_dirty = true;
    }

    const cJSON *total = cJSON_GetObjectItemCaseSensitive(obj, "total");
    if (cJSON_IsNull(total)) {
        provider->total_known = false;
        provider->total = 0.0f;
        ratio_dirty = true;
    } else if (total != NULL) {
        if (!cJSON_IsNumber(total) || !isfinite(total->valuedouble) ||
            total->valuedouble < 0.0 || total->valuedouble > 1e12) {
            return false;
        }
        provider->total_known = true;
        provider->total = (float)total->valuedouble;
        ratio_dirty = true;
    }

    const cJSON *percent = cJSON_GetObjectItemCaseSensitive(obj, "percent");
    if (percent != NULL) {
        if (!host_patch_percent(obj, "percent", &provider->percent_valid, &provider->percent)) {
            return false;
        }
    } else if (ratio_dirty) {
        provider->percent_valid = provider->known && provider->total_known && provider->total > 0.0f;
        if (provider->percent_valid) {
            provider->percent = provider->remaining * 100.0f / provider->total;
            if (provider->percent > 100.0f) {
                provider->percent = 100.0f;
            }
        } else {
            provider->percent = 0.0f;
        }
    }

    const cJSON *unit = cJSON_GetObjectItemCaseSensitive(obj, "unit");
    if (unit != NULL) {
        if (!cJSON_IsString(unit) || unit->valuestring == NULL) {
            return false;
        }
        const size_t len = strlen(unit->valuestring);
        if (len == 0 || len >= HOST_UNIT_LEN) {
            return false;
        }
        (void)snprintf(provider->unit, sizeof(provider->unit), "%s", unit->valuestring);
    }
    const cJSON *reset_at = cJSON_GetObjectItemCaseSensitive(obj, "reset_at");
    if (cJSON_IsNull(reset_at)) {
        provider->reset_at = 0;
    } else if (reset_at != NULL) {
        if (!cJSON_IsNumber(reset_at) || !isfinite(reset_at->valuedouble) ||
            reset_at->valuedouble < 0.0 || reset_at->valuedouble > 9007199254740991.0 ||
            reset_at->valuedouble != (double)(int64_t)reset_at->valuedouble) {
            return false;
        }
        provider->reset_at = (int64_t)reset_at->valuedouble;
    }
    return true;
}

static bool host_view_parse(const char *view, app_host_view_t *out)
{
    if (strcmp(view, "overview") == 0) {
        *out = HOST_VIEW_OVERVIEW;
    } else if (strcmp(view, "resources") == 0) {
        *out = HOST_VIEW_RESOURCES;
    } else if (strcmp(view, "quotas") == 0) {
        *out = HOST_VIEW_QUOTAS;
    } else if (strcmp(view, "ai") == 0) {
        *out = HOST_VIEW_AI;
    } else if (strcmp(view, "media") == 0) {
        *out = HOST_VIEW_MEDIA;
    } else {
        return false;
    }
    return true;
}

static bool host_ai_state_valid(const char *state)
{
    static const char *const states[] = { "idle", "listening", "thinking", "speaking", "error" };
    for (size_t i = 0; i < sizeof(states) / sizeof(states[0]); i++) {
        if (strcmp(state, states[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool host_agent_state_valid(const char *state)
{
    static const char *const states[] = { "idle", "working", "waiting_approval", "completed" };
    for (size_t i = 0; i < sizeof(states) / sizeof(states[0]); i++) {
        if (strcmp(state, states[i]) == 0) {
            return true;
        }
    }
    return false;
}

static esp_err_t h_host_status_post(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    size_t len = 0;
    char *body = read_body(req, WEB_CONFIG_BODY_MAX, &len);
    if (body == NULL) {
        return send_err(req, 400, "请求体为空、超过 4KB 或读取不完整");
    }
    cJSON *root = cJSON_ParseWithLength(body, len);
    free(body);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return send_err(req, 400, "JSON 根节点必须是对象");
    }

    const cJSON *version = cJSON_GetObjectItemCaseSensitive(root, "version");
    const cJSON *session = cJSON_GetObjectItemCaseSensitive(root, "session_id");
    const cJSON *seq = cJSON_GetObjectItemCaseSensitive(root, "seq");
    if (!cJSON_IsNumber(version) || version->valueint != 1 ||
        !cJSON_IsString(session) || !host_session_valid(session->valuestring) ||
        !cJSON_IsNumber(seq) || !isfinite(seq->valuedouble) || seq->valuedouble < 1.0 ||
        seq->valuedouble > 4294967295.0 || seq->valuedouble != (double)(uint32_t)seq->valuedouble) {
        cJSON_Delete(root);
        return send_err(req, 400, "version/session_id/seq 不符合协议 v1");
    }

    app_host_t *next = web_alloc_scratch(sizeof(*next));
    if (next == NULL) {
        cJSON_Delete(root);
        return send_err(req, 500, "oom");
    }
    esp_err_t err = app_state_host_snapshot(next);
    if (err != ESP_OK) {
        free(next);
        cJSON_Delete(root);
        return send_err(req, 503, "状态服务正忙，请稍后重试");
    }
    (void)snprintf(next->session_id, sizeof(next->session_id), "%s", session->valuestring);
    next->seq = (uint32_t)seq->valuedouble;

    const cJSON *hostname = cJSON_GetObjectItemCaseSensitive(root, "hostname");
    if (hostname != NULL) {
        if (!cJSON_IsString(hostname) || hostname->valuestring == NULL) {
            free(next);
            cJSON_Delete(root);
            return send_err(req, 400, "hostname 必须是字符串");
        }
        const size_t n = strlen(hostname->valuestring);
        if (n == 0 || n >= HOST_NAME_LEN) {
            free(next);
            cJSON_Delete(root);
            return send_err(req, 400, "hostname 长度必须为 1..31 字节");
        }
        (void)snprintf(next->hostname, sizeof(next->hostname), "%s", hostname->valuestring);
    } else if (next->hostname[0] == '\0') {
        (void)snprintf(next->hostname, sizeof(next->hostname), "PC");
    }

    bool valid = true;
    const cJSON *view = cJSON_GetObjectItemCaseSensitive(root, "view");
    if (view != NULL) {
        if (!cJSON_IsString(view) || view->valuestring == NULL ||
            !host_view_parse(view->valuestring, &next->view)) {
            valid = false;
        }
    }
    const cJSON *resources = cJSON_GetObjectItemCaseSensitive(root, "resources");
    if (resources != NULL) {
        if (!cJSON_IsObject(resources)) {
            valid = false;
        } else {
            valid = valid &&
                    host_patch_percent(resources, "cpu_percent", &next->cpu_valid, &next->cpu_percent) &&
                    host_patch_percent(resources, "memory_percent", &next->memory_valid, &next->memory_percent) &&
                    host_patch_percent(resources, "gpu_percent", &next->gpu_valid, &next->gpu_percent) &&
                    host_patch_nonneg_float(resources, "net_up_kbps", &next->net_up_valid, &next->net_up_kbps) &&
                    host_patch_nonneg_float(resources, "net_down_kbps", &next->net_down_valid, &next->net_down_kbps);
        }
    }
    const cJSON *providers = cJSON_GetObjectItemCaseSensitive(root, "providers");
    if (providers != NULL) {
        if (!cJSON_IsObject(providers)) {
            valid = false;
        } else {
            valid = valid && host_patch_provider(providers, "kimi", &next->kimi) &&
                    host_patch_provider(providers, "kimi_5h", &next->kimi_5h) &&
                    host_patch_provider(providers, "deepseek", &next->deepseek) &&
                    host_patch_provider(providers, "gemini", &next->gemini) &&
                    host_patch_provider(providers, "gemini_5h", &next->gemini_5h);
            const cJSON *pref = cJSON_GetObjectItemCaseSensitive(providers, "preferred");
            if (valid && cJSON_IsString(pref) && pref->valuestring != NULL) {
                if (strcmp(pref->valuestring, "gemini") == 0 || strcmp(pref->valuestring, "kimi") == 0) {
                    (void)snprintf(next->preferred_quota, sizeof(next->preferred_quota), "%s", pref->valuestring);
                } else {
                    valid = false;
                }
            }
        }
    }
    const cJSON *agent = cJSON_GetObjectItemCaseSensitive(root, "agent");
    if (agent != NULL) {
        if (!cJSON_IsObject(agent)) {
            valid = false;
        } else {
            const cJSON *aname = cJSON_GetObjectItemCaseSensitive(agent, "name");
            if (cJSON_IsNull(aname)) {
                next->agent_name[0] = '\0';
            } else if (aname != NULL) {
                if (!cJSON_IsString(aname) || aname->valuestring == NULL) {
                    valid = false;
                } else {
                    (void)snprintf(next->agent_name, sizeof(next->agent_name), "%s", aname->valuestring);
                }
            }
            const cJSON *astate = cJSON_GetObjectItemCaseSensitive(agent, "state");
            if (astate != NULL) {
                if (!cJSON_IsString(astate) || astate->valuestring == NULL ||
                    !host_agent_state_valid(astate->valuestring)) {
                    valid = false;
                } else {
                    (void)snprintf(next->agent_state, sizeof(next->agent_state), "%s", astate->valuestring);
                    next->agent_valid = true;
                }
            }
            const cJSON *adetail = cJSON_GetObjectItemCaseSensitive(agent, "detail");
            if (cJSON_IsNull(adetail)) {
                next->agent_detail[0] = '\0';
            } else if (adetail != NULL) {
                if (!cJSON_IsString(adetail) || adetail->valuestring == NULL) {
                    valid = false;
                } else {
                    (void)snprintf(next->agent_detail, sizeof(next->agent_detail), "%s", adetail->valuestring);
                }
            }
        }
    }
    const cJSON *ai = cJSON_GetObjectItemCaseSensitive(root, "ai");
    if (ai != NULL) {
        if (!cJSON_IsObject(ai)) {
            valid = false;
        } else {
            const cJSON *state = cJSON_GetObjectItemCaseSensitive(ai, "state");
            if (state != NULL) {
                if (!cJSON_IsString(state) || state->valuestring == NULL ||
                    !host_ai_state_valid(state->valuestring)) {
                    valid = false;
                } else {
                    (void)snprintf(next->ai_state, sizeof(next->ai_state), "%s", state->valuestring);
                }
            }
            const cJSON *message = cJSON_GetObjectItemCaseSensitive(ai, "message");
            if (cJSON_IsNull(message)) {
                next->ai_message[0] = '\0';
            } else if (message != NULL) {
                if (!cJSON_IsString(message) || message->valuestring == NULL ||
                    strlen(message->valuestring) >= HOST_AI_MESSAGE_LEN) {
                    valid = false;
                } else {
                    (void)snprintf(next->ai_message, sizeof(next->ai_message), "%s", message->valuestring);
                }
            }
        }
    }
    cJSON_Delete(root);
    if (!valid) {
        free(next);
        return send_err(req, 400, "resources/providers/ai 字段类型或取值非法");
    }

    const uint32_t committed_seq = next->seq;
    err = app_state_host_commit(next);
    free(next);
    if (err == ESP_ERR_INVALID_STATE) {
        return send_err(req, 409, "同一会话的 seq 必须严格递增");
    }
    if (err != ESP_OK) {
        return send_err(req, 503, "状态提交失败，请稍后重试");
    }
    /* 数据流期间使用交互渲染和低延迟网络，停止后自动恢复原省电策略。 */
    pm_ctl_activity_ping(150);
    net_host_activity(500);

    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddNumberToObject(resp, "seq", committed_seq);
    cJSON_AddNumberToObject(resp, "stale_after_ms", HOST_STALE_MS);
    return send_json_obj(req, resp, 200);
}

/* ==========================================================================
 * SD 卡文件：原始 ICS 与 /sdcard/data 下的一般文件
 * ========================================================================== */
#define WEB_ICS_PATH       BSP_SDCARD_CALENDAR_DIR "/calendar.ics"
#define WEB_OTA_FILE_PATH  BSP_SDCARD_OTA_DIR "/firmware.bin"
#define WEB_OTA_TMP_PATH   BSP_SDCARD_OTA_DIR "/firmware.bin.tmp"
#define WEB_OTA_PROBE_PATH BSP_SDCARD_OTA_DIR "/.stage_probe"
#define WEB_SD_LOG_PATH    BSP_SDCARD_MOUNT_POINT "/log/app.log"
#define WEB_SD_LOG_PREV    BSP_SDCARD_MOUNT_POINT "/log/app.1.log"
#define WEB_ICS_MAX_BYTES  (4 * 1024 * 1024)
#define WEB_SD_LIST_MAX    64          /* 文件列表最多返回多少个（超出置 truncated） */

/* ICS 显式导入：覆盖前把当前日程备份成 POST /api/sched 能吃的 JSON */
#define WEB_SCHED_BACKUP_PATH    BSP_SDCARD_DATA_DIR "/schedule_backup.json"
#define WEB_SCHED_BACKUP_TMP     BSP_SDCARD_DATA_DIR "/schedule_backup.json.tmp"
#define WEB_SCHED_BACKUP_MAX     (64 * 1024)
#define WEB_ICS_IMPORT_DAYS_DEF  90
#define WEB_ICS_IMPORT_DAYS_MIN  7
#define WEB_ICS_IMPORT_DAYS_MAX  180

static esp_err_t commit_sd_replace(const char *tmp_path, const char *path)
{
    char bak_path[160];
    if (snprintf(bak_path, sizeof(bak_path), "%s.bak", path) >= (int)sizeof(bak_path)) {
        remove(tmp_path);
        return ESP_ERR_INVALID_ARG;
    }

    struct stat st;
    if (stat(bak_path, &st) == 0) {
        if (stat(path, &st) != 0) {
            (void)rename(bak_path, path);       /* 恢复上次未完成替换 */
        } else {
            (void)remove(bak_path);
        }
    }

    const bool had_old = stat(path, &st) == 0;
    if (had_old && rename(path, bak_path) != 0) {
        ESP_LOGE(TAG, "备份旧文件失败 %s: %s", path, strerror(errno));
        remove(tmp_path);
        return ESP_FAIL;
    }
    if (rename(tmp_path, path) != 0) {
        ESP_LOGE(TAG, "保存文件失败 %s: %s", path, strerror(errno));
        if (had_old) {
            (void)rename(bak_path, path);
        }
        remove(tmp_path);
        return ESP_FAIL;
    }
    if (had_old) {
        (void)remove(bak_path);
    }
    return ESP_OK;
}

static esp_err_t receive_to_sd_file(httpd_req_t *req, const char *path,
                                    size_t max_bytes, int *out_written)
{
    const int total = req->content_len;
    if (total <= 0 || (max_bytes > 0 && (size_t)total > max_bytes)) {
        return ESP_ERR_INVALID_SIZE;
    }

    char tmp_path[160];
    if (snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path) >= (int)sizeof(tmp_path)) {
        return ESP_ERR_INVALID_ARG;
    }
    FILE *f = fopen(tmp_path, "wb");
    if (f == NULL) {
        ESP_LOGE(TAG, "无法写入 %s: %s", tmp_path, strerror(errno));
        return ESP_FAIL;
    }

    char *buf = heap_caps_malloc(WEB_OTA_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = heap_caps_malloc(WEB_OTA_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (buf == NULL) {
        fclose(f);
        remove(tmp_path);
        return ESP_ERR_NO_MEM;
    }
    int remaining = total;
    int timeouts = 0;
    const int64_t deadline_us = esp_timer_get_time() + 120LL * 1000000LL;
    esp_err_t err = ESP_OK;
    while (remaining > 0) {
        if (esp_timer_get_time() > deadline_us) {
            err = ESP_ERR_TIMEOUT;
            break;
        }
        const int want = remaining < WEB_OTA_CHUNK ? remaining : WEB_OTA_CHUNK;
        const int n = httpd_req_recv(req, buf, want);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts < 10) {
                continue;
            }
            err = ESP_ERR_TIMEOUT;
            break;
        }
        if (n <= 0) {
            err = ESP_FAIL;
            break;
        }
        if (fwrite(buf, 1, (size_t)n, f) != (size_t)n) {
            err = ESP_ERR_NO_MEM;
            break;
        }
        remaining -= n;
    }
    heap_caps_free(buf);
    if (err == ESP_OK && (fflush(f) != 0 || fsync(fileno(f)) != 0)) {
        err = ESP_FAIL;
    }
    if (fclose(f) != 0 && err == ESP_OK) {
        err = ESP_FAIL;
    }
    if (err != ESP_OK) {
        remove(tmp_path);
        return err;
    }

    /* 写完先校验大小：FAT 上 fopen/fwrite 都返回成功、但文件并未真正落盘
     * （掉卡、空间不足）时只看返回值不够；rename 前必须确认字节数对得上。 */
    struct stat st;
    if (stat(tmp_path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size != (off_t)total) {
        ESP_LOGE(TAG, "写入 %s 后大小校验失败（期望 %d 字节）", tmp_path, total);
        remove(tmp_path);
        return ESP_FAIL;
    }

    const esp_err_t cerr = commit_sd_replace(tmp_path, path);
    if (cerr != ESP_OK) {
        return cerr;
    }
    *out_written = total;
    return ESP_OK;
}

static esp_err_t send_sd_file(httpd_req_t *req, const char *path, const char *type)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return send_err(req, 404, "SD 卡上没有这个文件");
    }
    char *buf = heap_caps_malloc(WEB_OTA_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = heap_caps_malloc(WEB_OTA_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (buf == NULL) {
        fclose(f);
        return send_err(req, 500, "内存不足");
    }
    httpd_resp_set_type(req, type);
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = ESP_OK;
    for (;;) {
        const size_t n = fread(buf, 1, WEB_OTA_CHUNK, f);
        if (n > 0 && httpd_resp_send_chunk(req, buf, (ssize_t)n) != ESP_OK) {
            err = ESP_FAIL;
            break;
        }
        if (n < WEB_OTA_CHUNK) {
            if (ferror(f)) {
                err = ESP_FAIL;
            }
            break;
        }
    }
    heap_caps_free(buf);
    fclose(f);
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, NULL, 0);
    }
    return err;
}

static bool sd_filename_valid(const char *name)
{
    const size_t n = name ? strlen(name) : 0;
    if (n == 0 || n > 96 || name[0] == '.') {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        const char c = name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

static esp_err_t h_calendar_ics(httpd_req_t *req)
{
    if (!web_auth_guard(req, req->method == HTTP_POST)) {
        return ESP_OK;
    }
    if (!bsp_sdcard_is_mounted()) {
        return send_err(req, 503, "SD 卡未挂载");
    }
    if (req->method == HTTP_GET) {
        return send_sd_file(req, WEB_ICS_PATH, "text/calendar");
    }

    /* 目录项可能已经丢失（例如 OTA 异常后 /sdcard/calendar 不见）：写前先补齐，
     * 否则就只能看着 fopen 返回 ENOENT。 */
    (void)bsp_sdcard_ensure_dirs();

    int written = 0;
    const esp_err_t err = receive_to_sd_file(req, WEB_ICS_PATH, WEB_ICS_MAX_BYTES, &written);
    if (err != ESP_OK) {
        return send_err(req, err == ESP_ERR_INVALID_SIZE ? 400 : 500,
                        err == ESP_ERR_INVALID_SIZE ? "ICS 为空或超过 4MB" : "ICS 写入 SD 卡失败");
    }
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddNumberToObject(resp, "written", written);
    cJSON_AddStringToObject(resp, "path", WEB_ICS_PATH);
    return send_json_obj(req, resp, 200);
}

/* --------------------------------------------------------------------------
 * POST /api/calendar/ics/import?days=N
 *   —— 把 /sdcard/calendar/calendar.ics 解析、展开 RRULE 子集，
 *      备份当前日程后**原子替换**全部日程。
 *
 * 为什么备份要手写 JSON 而不是 cJSON：
 *   200 条日程 = 200 个对象 + 1600 个字符串节点，cJSON 会从内部 RAM
 *   反复分配（每节点 ~64 字节），20KB 日程能吃掉几十 KB 内部堆，
 *   而 httpd/UI 正在用同一块内存。手写只花一块 64KB PSRAM。
 *
 * 顺序保证：解析 → 备份落盘（fsync + rename）→ scheduler_replace_all。
 * 任何一步失败都直接返回，旧日程一个字节都不动。
 * -------------------------------------------------------------------------- */

/** 手写 JSON 输出缓冲：所有写入都检查容量，溢出置 overflow 后由调用方失败。 */
typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
    bool   overflow;
} web_jbuf_t;

static void jb_putc(web_jbuf_t *b, char ch)
{
    if (b->len + 1 >= b->cap) {
        b->overflow = true;
        return;
    }
    b->buf[b->len++] = ch;
    b->buf[b->len] = '\0';
}

static void jb_raw(web_jbuf_t *b, const char *s)
{
    while (*s != '\0') {
        jb_putc(b, *s++);
    }
}

/** 十进制无符号整数（手工转换，避免 %u 的 -Wformat-truncation 风险）。 */
static void jb_uint(web_jbuf_t *b, unsigned v)
{
    char tmp[12];
    size_t n = 0;

    if (v == 0) {
        jb_putc(b, '0');
        return;
    }
    while (v > 0 && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0) {
        jb_putc(b, tmp[--n]);
    }
}

/** JSON 字符串：转义 " \ 和 <0x20 控制字符，UTF-8 原样输出。 */
static void jb_str(web_jbuf_t *b, const char *s)
{
    static const char hex[] = "0123456789abcdef";

    jb_putc(b, '"');
    for (; *s != '\0'; s++) {
        const unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            jb_putc(b, '\\');
            jb_putc(b, (char)c);
        } else if (c < 0x20) {
            jb_putc(b, '\\');
            jb_putc(b, 'u');
            jb_putc(b, '0');
            jb_putc(b, '0');
            jb_putc(b, hex[c >> 4]);
            jb_putc(b, hex[c & 0x0F]);
        } else {
            jb_putc(b, (char)c);
        }
    }
    jb_putc(b, '"');
}

/**
 * @brief 把当前日程序列化并写到 /sdcard/data/schedule_backup.json。
 *
 * 格式与 POST /api/sched 的输入完全一致，出问题时可以把备份文件原样
 * 传回 /api/sched 恢复：
 *   {"mode":"replace","items":[{"id":N,"date":"...","start":"...",
 *    "end":"...","title":"...","location":"...","all_day":false}, ...]}
 *
 * 先写 .tmp → fflush → fsync，再经 commit_sd_replace() 用 .bak 保存旧版本；
 * 改名失败会恢复旧文件，下次替换也会先恢复上次中断留下的 .bak。
 *
 * @return true 已落盘；false 内存不足/写失败（调用方必须中止导入）。
 */
static bool sched_backup_write(const sched_event_t *evs, uint8_t n, size_t *out_len)
{
    char *buf = heap_caps_malloc(WEB_SCHED_BACKUP_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = heap_caps_malloc(WEB_SCHED_BACKUP_MAX, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (buf == NULL) {
        ESP_LOGE(TAG, "备份缓冲 %d 字节分配失败", WEB_SCHED_BACKUP_MAX);
        return false;
    }

    web_jbuf_t b = { .buf = buf, .cap = WEB_SCHED_BACKUP_MAX, .len = 0, .overflow = false };
    buf[0] = '\0';

    jb_raw(&b, "{\"mode\":\"replace\",\"items\":[");
    for (uint8_t i = 0; i < n && !b.overflow; i++) {
        if (i > 0) {
            jb_putc(&b, ',');
        }
        jb_raw(&b, "{\"id\":");
        jb_uint(&b, evs[i].id);
        jb_raw(&b, ",\"date\":");
        jb_str(&b, evs[i].date);
        jb_raw(&b, ",\"start\":");
        jb_str(&b, evs[i].start);
        jb_raw(&b, ",\"end\":");
        jb_str(&b, evs[i].end);
        jb_raw(&b, ",\"title\":");
        jb_str(&b, evs[i].title);
        jb_raw(&b, ",\"location\":");
        jb_str(&b, evs[i].location);
        jb_raw(&b, ",\"all_day\":");
        jb_raw(&b, evs[i].all_day ? "true" : "false");
        jb_putc(&b, '}');
    }
    jb_raw(&b, "]}");

    if (b.overflow) {
        ESP_LOGE(TAG, "备份 JSON 超过 %d 字节，已中止", WEB_SCHED_BACKUP_MAX);
        free(buf);
        return false;
    }

    FILE *f = fopen(WEB_SCHED_BACKUP_TMP, "wb");
    if (f == NULL) {
        ESP_LOGE(TAG, "无法写备份 %s: %s", WEB_SCHED_BACKUP_TMP, strerror(errno));
        free(buf);
        return false;
    }
    bool ok = (fwrite(buf, 1, b.len, f) == b.len);
    if (ok && (fflush(f) != 0 || fsync(fileno(f)) != 0)) {
        ok = false;
    }
    if (fclose(f) != 0) {
        ok = false;
    }
    free(buf);

    if (!ok) {
        ESP_LOGE(TAG, "备份写入失败，已删除临时文件");
        remove(WEB_SCHED_BACKUP_TMP);
        return false;
    }
    if (commit_sd_replace(WEB_SCHED_BACKUP_TMP, WEB_SCHED_BACKUP_PATH) != ESP_OK) {
        return false;
    }
    if (out_len != NULL) {
        *out_len = b.len;
    }
    return true;
}

static esp_err_t h_calendar_ics_import(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    if (!bsp_sdcard_is_mounted()) {
        return send_err(req, 503, "SD 卡未挂载");
    }

    /* 先确认源文件存在（不存在给 404，而不是"没有可导入日程"的 400） */
    FILE *probe = fopen(WEB_ICS_PATH, "rb");
    if (probe == NULL) {
        return send_err(req, 404, "SD 卡上没有 calendar.ics，请先上传");
    }
    fclose(probe);

    int days = WEB_ICS_IMPORT_DAYS_DEF;
    char qv[16];
    if (query_value(req, "days", qv, sizeof(qv))) {
        const long v = strtol(qv, NULL, 10);
        if (v > 0) {
            days = (v > WEB_ICS_IMPORT_DAYS_MAX) ? WEB_ICS_IMPORT_DAYS_MAX : (int)v;
        }
    }
    if (days < WEB_ICS_IMPORT_DAYS_MIN) {
        days = WEB_ICS_IMPORT_DAYS_MIN;
    }
    if (days > WEB_ICS_IMPORT_DAYS_MAX) {
        days = WEB_ICS_IMPORT_DAYS_MAX;
    }

    /* 展开结果：200 条 × 88 字节 ≈ 17KB，放 PSRAM */
    sched_event_t *evs = heap_caps_malloc(sizeof(sched_event_t) * SCHED_MAX_EVENTS,
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (evs == NULL) {
        evs = heap_caps_malloc(sizeof(sched_event_t) * SCHED_MAX_EVENTS,
                               MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (evs == NULL) {
        return send_err(req, 500, "内存不足（约 20KB），未修改日程");
    }

    ical_stats_t st;
    memset(&st, 0, sizeof(st));
    esp_err_t err = ical_import_file(WEB_ICS_PATH, days, evs, SCHED_MAX_EVENTS, &st);
    if (err == ESP_ERR_INVALID_ARG) {
        free(evs);
        return send_err(req, 409, "系统时间未同步或参数非法");
    }
    if (err == ESP_ERR_NOT_FOUND) {
        free(evs);
        return send_err(req, 400, "ICS 里没有可导入的日程");
    }
    if (err == ESP_ERR_INVALID_SIZE) {
        free(evs);
        return send_err(req, 400, "ICS 超过 4MB 或日程数组容量为 0");
    }
    if (err != ESP_OK) {
        free(evs);
        return send_err(req, 500, "读取 SD 卡上的 ICS 失败，未修改日程");
    }

    /* 读当前日程 → 备份。备份失败就中止：不允许"没备份就覆盖"。 */
    sched_event_t *cur = heap_caps_malloc(sizeof(sched_event_t) * SCHED_MAX_EVENTS,
                                          MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (cur == NULL) {
        cur = heap_caps_malloc(sizeof(sched_event_t) * SCHED_MAX_EVENTS,
                               MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (cur == NULL) {
        free(evs);
        return send_err(req, 500, "内存不足，未修改日程");
    }
    uint8_t cur_n = 0;
    err = scheduler_list_all(cur, SCHED_MAX_EVENTS, &cur_n);
    if (err != ESP_OK) {
        free(cur);
        free(evs);
        return send_err(req, 500, "读取当前日程失败，未修改日程");
    }

    size_t backup_len = 0;
    const bool backup_ok = sched_backup_write(cur, cur_n, &backup_len);
    free(cur);
    if (!backup_ok) {
        free(evs);
        return send_err(req, 500, "备份当前日程失败，已中止导入（旧日程未修改）");
    }

    size_t written = 0;
    size_t bad_index = (size_t)-1;
    err = scheduler_replace_all(evs, (size_t)st.imported, &written, &bad_index);
    free(evs);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ICS 导入替换失败: %s（旧日程保留）", esp_err_to_name(err));
        if (err == ESP_ERR_INVALID_ARG) {
            return send_err(req, 500, "解析结果未通过日程校验，旧日程未修改");
        }
        if (err == ESP_ERR_INVALID_SIZE) {
            return send_err(req, 400, "日程超过上限，旧日程未修改");
        }
        return send_err(req, 500, "写入 NVS 失败，旧日程未修改");
    }

    if (ui_schedule_changed != NULL) {
        ui_schedule_changed();
    }
    ESP_LOGI(TAG, "ICS 导入成功：写入 %u 条（窗口 %s~%s，解析 VEVENT %d，截断 %d，"
                  "不支持 %d，跳过 %d，备份 %u 字节）",
             (unsigned)written, st.window_from, st.window_to, st.parsed_vevents,
             st.dropped_cap, st.unsupported_rrule, st.skipped_invalid,
             (unsigned)backup_len);

    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddNumberToObject(resp, "written", (double)written);
    cJSON_AddNumberToObject(resp, "parsed", st.parsed_vevents);
    cJSON_AddNumberToObject(resp, "expanded", st.expanded);
    cJSON_AddNumberToObject(resp, "imported", st.imported);
    cJSON_AddNumberToObject(resp, "dropped_cap", st.dropped_cap);
    cJSON_AddNumberToObject(resp, "unsupported_rrule", st.unsupported_rrule);
    cJSON_AddNumberToObject(resp, "skipped_invalid", st.skipped_invalid);
    cJSON_AddNumberToObject(resp, "window_days", st.window_days);
    cJSON_AddStringToObject(resp, "window_from", st.window_from);
    cJSON_AddStringToObject(resp, "window_to", st.window_to);
    cJSON_AddStringToObject(resp, "backup_path", WEB_SCHED_BACKUP_PATH);
    return send_json_obj(req, resp, 200);
}

static esp_err_t h_sd_file(httpd_req_t *req)
{
    if (!web_auth_guard(req, req->method == HTTP_POST)) {
        return ESP_OK;
    }
    if (!bsp_sdcard_is_mounted()) {
        return send_err(req, 503, "SD 卡未挂载");
    }
    char name[100];
    if (!query_value(req, "name", name, sizeof(name)) || !sd_filename_valid(name)) {
        return send_err(req, 400, "name 仅支持 1~96 位字母、数字、点、下划线和连字符");
    }
    char path[192];
    snprintf(path, sizeof(path), BSP_SDCARD_DATA_DIR "/%s", name);
    if (req->method == HTTP_GET) {
        return send_sd_file(req, path, "application/octet-stream");
    }

    /* 同 ICS：/sdcard/data 的目录项可能在运行期丢失，写前补一次。 */
    (void)bsp_sdcard_ensure_dirs();

    int written = 0;
    const esp_err_t err = receive_to_sd_file(req, path, 16 * 1024 * 1024, &written);
    if (err != ESP_OK) {
        return send_err(req, err == ESP_ERR_INVALID_SIZE ? 400 : 500, "文件写入 SD 卡失败");
    }
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddNumberToObject(resp, "written", written);
    cJSON_AddStringToObject(resp, "path", path);
    return send_json_obj(req, resp, 200);
}

/* --------------------------------------------------------------------------
 * GET /api/sd  —  SD 卡状态 + /sdcard/data 文件列表 + 运行日志大小
 * -------------------------------------------------------------------------- */

/** 文件列表项：名字上限与 sd_filename_valid() 一致（96），留 3 字节余量。 */
typedef struct {
    char     name[100];
    uint64_t size;
} web_sd_entry_t;

static int sd_entry_cmp(const void *a, const void *b)
{
    return strcmp(((const web_sd_entry_t *)a)->name, ((const web_sd_entry_t *)b)->name);
}

/** @brief 普通文件大小；不存在 / 不是普通文件返回 0。 */
static uint64_t sd_regular_size(const char *path)
{
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
        return 0;
    }
    return (uint64_t)st.st_size;
}

static esp_err_t h_sd_info(httpd_req_t *req)
{
    if (!web_auth_guard(req, false)) {
        return ESP_OK;
    }

    const bool mounted = bsp_sdcard_is_mounted();
    uint64_t total = 0;
    uint64_t freeb = 0;
    if (mounted) {
        (void)bsp_sdcard_usage(&total, &freeb);
    }
    const uint64_t used = (total > freeb) ? (total - freeb) : 0;

    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddBoolToObject(resp, "mounted", mounted);
    cJSON_AddStringToObject(resp, "mount", BSP_SDCARD_MOUNT_POINT);
    cJSON_AddNumberToObject(resp, "total", (double)total);
    cJSON_AddNumberToObject(resp, "free", (double)freeb);
    cJSON_AddNumberToObject(resp, "used", (double)used);

    cJSON *files = cJSON_AddArrayToObject(resp, "files");
    if (files == NULL) {
        cJSON_Delete(resp);
        return send_err(req, 500, "oom");
    }

    bool truncated = false;
    if (mounted) {
        /* 64 项 × 约 112 字节 ≈ 7KB：放 PSRAM，不占内部 RAM，也不放到
         * httpd 的 8KB 栈上（栈必须留给 OTA 写 Flash 用）。 */
        web_sd_entry_t *ents = heap_caps_malloc(WEB_SD_LIST_MAX * sizeof(*ents),
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (ents == NULL) {
            ents = heap_caps_malloc(WEB_SD_LIST_MAX * sizeof(*ents),
                                    MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
        if (ents == NULL) {
            cJSON_Delete(resp);
            return send_err(req, 500, "oom");
        }

        size_t n = 0;
        DIR *dir = opendir(BSP_SDCARD_DATA_DIR);
        if (dir != NULL) {
            struct dirent *de = NULL;
            while ((de = readdir(dir)) != NULL) {
                /* 复用 POST/GET 的文件名校验：非法名字根本不进列表 */
                if (!sd_filename_valid(de->d_name)) {
                    continue;
                }
                char path[192];
                if (snprintf(path, sizeof(path), BSP_SDCARD_DATA_DIR "/%s",
                             de->d_name) >= (int)sizeof(path)) {
                    continue;
                }
                struct stat st;
                if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
                    continue;
                }
                if (n < WEB_SD_LIST_MAX) {
                    (void)strlcpy(ents[n].name, de->d_name, sizeof(ents[n].name));
                    ents[n].size = (uint64_t)st.st_size;
                    n++;
                } else {
                    truncated = true;
                }
            }
            closedir(dir);
        } else {
            ESP_LOGW(TAG, "打开 %s 失败: %s", BSP_SDCARD_DATA_DIR, strerror(errno));
        }

        qsort(ents, n, sizeof(*ents), sd_entry_cmp);
        for (size_t i = 0; i < n; i++) {
            cJSON *o = cJSON_CreateObject();
            if (o == NULL) {
                truncated = true;       /* JSON 内存不够：已有的照常返回 */
                break;
            }
            cJSON_AddStringToObject(o, "name", ents[i].name);
            cJSON_AddNumberToObject(o, "size", (double)ents[i].size);
            cJSON_AddItemToArray(files, o);
        }
        free(ents);
    }
    cJSON_AddBoolToObject(resp, "truncated", truncated);

    if (mounted) {
        cJSON *log = cJSON_AddObjectToObject(resp, "log");
        if (log != NULL) {
            cJSON_AddStringToObject(log, "path", WEB_SD_LOG_PATH);
            cJSON_AddNumberToObject(log, "size", (double)sd_regular_size(WEB_SD_LOG_PATH));
            cJSON_AddNumberToObject(log, "prev_size", (double)sd_regular_size(WEB_SD_LOG_PREV));
        }
    } else {
        cJSON_AddNullToObject(resp, "log");
    }

    return send_json_obj(req, resp, 200);
}

/* --------------------------------------------------------------------------
 * GET /api/sd/log?tail=N  —  运行日志文件尾部（默认 4KB，夹取 512..16384）
 * -------------------------------------------------------------------------- */
static esp_err_t h_sd_log(httpd_req_t *req)
{
    if (!web_auth_guard(req, false)) {
        return ESP_OK;
    }
    if (!bsp_sdcard_is_mounted()) {
        return send_err(req, 503, "SD 卡未挂载");
    }

    size_t tail = 4096;
    char qv[16];
    if (query_value(req, "tail", qv, sizeof(qv))) {
        const long v = strtol(qv, NULL, 10);
        if (v > 0) {
            tail = (size_t)v;
        }
    }
    if (tail < 512) {
        tail = 512;
    }
    if (tail > 16384) {
        tail = 16384;
    }

    /* 16KB 不能放栈上（httpd 任务栈只有 8KB），优先 PSRAM */
    char *buf = heap_caps_malloc(tail + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = heap_caps_malloc(tail + 1, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (buf == NULL) {
        return send_err(req, 500, "oom");
    }
    size_t n = 0;
    const esp_err_t err = sd_log_read_tail(buf, tail + 1, tail, &n);
    if (err != ESP_OK) {
        free(buf);
        return send_err(req, err == ESP_ERR_NOT_FOUND ? 404 : 500,
                        err == ESP_ERR_NOT_FOUND ? "SD 卡上还没有运行日志" : "读取日志失败");
    }

    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t rc = httpd_resp_send(req, buf, (ssize_t)n);
    free(buf);
    return rc;
}

/* --------------------------------------------------------------------------
 * DELETE /api/file?name=...  —  删除 /sdcard/data 下的文件
 * -------------------------------------------------------------------------- */
static esp_err_t h_sd_file_delete(httpd_req_t *req)
{
    /* 删除有副作用：令牌 + Origin / Sec-Fetch-Site 检查 */
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    if (!bsp_sdcard_is_mounted()) {
        return send_err(req, 503, "SD 卡未挂载");
    }

    char name[100];
    if (!query_value(req, "name", name, sizeof(name)) || !sd_filename_valid(name)) {
        return send_err(req, 400, "name 仅支持 1~96 位字母、数字、点、下划线和连字符");
    }
    char path[192];
    if (snprintf(path, sizeof(path), BSP_SDCARD_DATA_DIR "/%s", name) >= (int)sizeof(path)) {
        return send_err(req, 400, "name 太长");
    }

    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        return send_err(req, 404, "SD 卡上没有这个文件");
    }
    if (remove(path) != 0) {
        ESP_LOGW(TAG, "删除 %s 失败: %s", path, strerror(errno));
        return send_err(req, 500, "删除文件失败");
    }
    ESP_LOGI(TAG, "已删除 SD 卡文件 %s", path);

    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    cJSON_AddStringToObject(resp, "removed", name);
    return send_json_obj(req, resp, 200);
}

/* ==========================================================================
 * POST /api/ota  —  请求体就是 .bin
 *
 * SD 暂存是"尽力而为"的（D3 修复，详见 README §2 / §17.1）：
 *   · 读请求体**之前**先探测 SD 能否落文件；探测失败就改走 HTTP 直写，
 *     此时 body 还没被消费，切换路径是安全的；
 *   · 暂存先写 .tmp，fsync + 校验字节数后再 rename；
 *   · rename 失败（FAT 目录项丢失时会返回 ENOENT）只要 .tmp 仍可读且大小
 *     正确，就用它继续回读写 Flash，不再让一次好好的 OTA 直接 500；
 *   · 任何失败分支都补一次目录项并恢复运行日志落盘。
 * ========================================================================== */

/** 写前探测：确认 OTA 目录真的能建文件（目录项丢失时先补齐）。 */
static bool sd_staging_ready(void)
{
    if (!bsp_sdcard_is_mounted()) {
        return false;
    }
    (void)bsp_sdcard_ensure_dirs();

    FILE *f = fopen(WEB_OTA_PROBE_PATH, "wb");
    if (f == NULL) {
        ESP_LOGW(TAG, "SD 暂存探测失败（打开 %s: %s）",
                 WEB_OTA_PROBE_PATH, strerror(errno));
        return false;
    }
    bool ok = (fwrite("probe", 1, 5, f) == 5);
    if (ok && (fflush(f) != 0 || fsync(fileno(f)) != 0)) {
        ok = false;
    }
    if (fclose(f) != 0) {
        ok = false;
    }
    if (ok) {
        struct stat st;
        ok = (stat(WEB_OTA_PROBE_PATH, &st) == 0 && S_ISREG(st.st_mode) &&
              st.st_size == 5);
    }
    (void)remove(WEB_OTA_PROBE_PATH);
    if (!ok) {
        ESP_LOGW(TAG, "SD 暂存探测失败（写入/回读校验 %s 不通过）",
                 WEB_OTA_PROBE_PATH);
    }
    return ok;
}

/** 删除 OTA 暂存文件：不存在静默，其它错误只告警。 */
static void ota_remove_staged(const char *path)
{
    if (path == NULL || path[0] == '\0') {
        return;
    }
    if (remove(path) == 0) {
        ESP_LOGI(TAG, "已删除 OTA 暂存文件 %s", path);
    } else if (errno != ENOENT) {
        ESP_LOGW(TAG, "删除 OTA 暂存文件 %s 失败: %s", path, strerror(errno));
    }
}

/**
 * @brief 把 OTA 请求体流式写入 SD 暂存文件（先 .tmp，校验后 rename）。
 *
 * 与 receive_to_sd_file 的差异（也是 D3 的修复点）：
 *   · 先 ensure_dirs，再删旧 firmware.bin；
 *   · 写完 stat 校验字节数；
 *   · rename 失败不再直接失败：.tmp 完整可读就返回它，让调用方继续回读；
 *   · 任一步失败都再 ensure_dirs()，把丢失的目录项补回来给后续业务用。
 *
 * @param[out] chosen_path 实际可回读的路径（final 或 .tmp）
 * @param[in]  path_cap    chosen_path 的容量（>= 64 足够）
 * @param[out] used_tmp    true 表示退回用了 .tmp
 * @return ESP_OK 成功；其它表示失败（调用方负责 sd_log_resume()）
 */
static esp_err_t ota_stage_to_sd(httpd_req_t *req, int total,
                                 char *chosen_path, size_t path_cap, bool *used_tmp)
{
    (void)bsp_sdcard_ensure_dirs();

    /* 旧文件先删：FAT 上 rename 不保证覆盖已存在的目标（D3 的触发点之一）。 */
    if (remove(WEB_OTA_FILE_PATH) != 0 && errno != ENOENT) {
        ESP_LOGW(TAG, "删除旧 OTA 暂存文件 %s 失败: %s（继续覆盖写）",
                 WEB_OTA_FILE_PATH, strerror(errno));
    }

    FILE *f = fopen(WEB_OTA_TMP_PATH, "wb");
    if (f == NULL) {
        ESP_LOGE(TAG, "无法写入 %s: %s", WEB_OTA_TMP_PATH, strerror(errno));
        (void)bsp_sdcard_ensure_dirs();
        return ESP_FAIL;
    }

    char *buf = heap_caps_malloc(WEB_OTA_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = heap_caps_malloc(WEB_OTA_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (buf == NULL) {
        fclose(f);
        (void)remove(WEB_OTA_TMP_PATH);
        return ESP_ERR_NO_MEM;
    }
    int remaining = total;
    int timeouts = 0;
    const int64_t deadline_us = esp_timer_get_time() + 180LL * 1000000LL;
    esp_err_t err = ESP_OK;
    while (remaining > 0) {
        if (esp_timer_get_time() > deadline_us) {
            err = ESP_ERR_TIMEOUT;
            break;
        }
        const int want = (remaining < WEB_OTA_CHUNK) ? remaining : WEB_OTA_CHUNK;
        const int n = httpd_req_recv(req, buf, want);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts < 10) {
                continue;           /* 与 receive_to_sd_file 一致：10 次超时才失败 */
            }
            err = ESP_ERR_TIMEOUT;
            break;
        }
        if (n <= 0) {
            err = ESP_FAIL;
            break;
        }
        if (fwrite(buf, 1, (size_t)n, f) != (size_t)n) {
            err = ESP_ERR_NO_MEM;
            break;
        }
        remaining -= n;
    }
    heap_caps_free(buf);
    if (err == ESP_OK && (fflush(f) != 0 || fsync(fileno(f)) != 0)) {
        ESP_LOGE(TAG, "刷新 %s 失败: %s", WEB_OTA_TMP_PATH, strerror(errno));
        err = ESP_FAIL;
    }
    if (fclose(f) != 0 && err == ESP_OK) {
        ESP_LOGE(TAG, "关闭 %s 失败: %s", WEB_OTA_TMP_PATH, strerror(errno));
        err = ESP_FAIL;
    }
    if (err != ESP_OK) {
        (void)remove(WEB_OTA_TMP_PATH);
        (void)bsp_sdcard_ensure_dirs();
        return err;
    }

    struct stat st;
    if (stat(WEB_OTA_TMP_PATH, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size != (off_t)total) {
        ESP_LOGE(TAG, "SD 暂存文件大小校验失败（%s，期望 %d 字节）",
                 WEB_OTA_TMP_PATH, total);
        (void)remove(WEB_OTA_TMP_PATH);
        (void)bsp_sdcard_ensure_dirs();
        return ESP_FAIL;
    }

    bool use_tmp = false;
    if (rename(WEB_OTA_TMP_PATH, WEB_OTA_FILE_PATH) != 0) {
        const int rerr = errno;     /* 后面还要 fopen，errno 会被改写，先存下来 */
        ESP_LOGW(TAG, "OTA 暂存改名失败 %s -> %s: %s（尝试改用 .tmp 回读）",
                 WEB_OTA_TMP_PATH, WEB_OTA_FILE_PATH, strerror(rerr));
        /* 目录项丢失时 rename 会 ENOENT，但 .tmp 往往仍然可读：
         * 只要它存在且大小正确，就继续用它回读写 Flash，不把这次 OTA 判死。 */
        FILE *chk = fopen(WEB_OTA_TMP_PATH, "rb");
        struct stat tst;
        bool tmp_ok = false;
        if (chk != NULL && stat(WEB_OTA_TMP_PATH, &tst) == 0 &&
            S_ISREG(tst.st_mode) && tst.st_size == (off_t)total) {
            tmp_ok = true;
        }
        if (chk != NULL) {
            fclose(chk);
        }
        if (!tmp_ok) {
            ESP_LOGE(TAG, "OTA 暂存文件 %s 不可读，放弃本次 OTA", WEB_OTA_TMP_PATH);
            (void)remove(WEB_OTA_TMP_PATH);
            (void)bsp_sdcard_ensure_dirs();
            return ESP_FAIL;
        }
        use_tmp = true;
    }

    if (chosen_path != NULL && path_cap > 0) {
        (void)snprintf(chosen_path, path_cap, "%s",
                       use_tmp ? WEB_OTA_TMP_PATH : WEB_OTA_FILE_PATH);
    }
    if (used_tmp != NULL) {
        *used_tmp = use_tmp;
    }
    return ESP_OK;
}

static esp_err_t h_ota_post(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    const int total = req->content_len;
    if (total <= 0) {
        return send_err(req, 400, "缺少 Content-Length（请用原始二进制 POST）");
    }

    const esp_partition_t *upd = esp_ota_get_next_update_partition(NULL);
    if (upd == NULL) {
        return send_err(req, 500, "没有可用的 OTA 分区");
    }
    if (total > (int)upd->size) {
        return send_err(req, 400, "固件比分区还大");
    }

    /* ?keep=1：OTA 成功后保留 SD 暂存文件（排障 / 复测"目标已存在"路径用）。
     * 默认行为不变：成功后删除。 */
    bool keep_staged = false;
    char qv[16];
    if (query_value(req, "keep", qv, sizeof(qv)) && qv[0] == '1') {
        keep_staged = true;
    }

    /* OTA 期间会反复读写 SD 卡（暂存固件 + 回读），先暂停运行日志落盘，
     * 避免 sdlog 任务与 OTA 抢 FAT/总线。下面**每一个** return 分支都要
     * sd_log_resume()，否则 OTA 失败后日志会一直不落盘。 */
    sd_log_pause();

    /* ★ 必须在**读请求体之前**决定走 SD 暂存还是 HTTP 直写：暂存探测失败时
     *   请求体一个字节都还没读，此时切直写是安全的；反过来先读 body 再发现
     *   SD 不可用，就只能失败。 */
    char staged_path[192] = {0};
    bool staged_used_tmp = false;
    bool staged = false;
    if (bsp_sdcard_is_mounted()) {
        if (sd_staging_ready()) {
            staged = true;
        } else {
            ESP_LOGW(TAG, "SD 暂存不可用（卡/文件系统异常），改为 HTTP 直写 Flash");
        }
    }

    if (staged) {
        ESP_LOGI(TAG, "OTA 先写入 SD 卡暂存（%d 字节）", total);
        const esp_err_t serr = ota_stage_to_sd(req, total, staged_path,
                                               sizeof(staged_path), &staged_used_tmp);
        if (serr != ESP_OK) {
            sd_log_resume();
            return send_err(req, 500, "固件写入 SD 卡失败，未改动 OTA 分区");
        }
    }

    ESP_LOGI(TAG, "OTA 开始：%d 字节 → 分区 %s（当前 %s，来源 %s）", total, upd->label,
             esp_ota_get_running_partition()->label,
             staged ? (staged_used_tmp ? "SD(.tmp)" : "SD") : "HTTP");

    esp_ota_handle_t handle = 0;
    esp_err_t err = esp_ota_begin(upd, (size_t)total, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_begin 失败: %s", esp_err_to_name(err));
        if (staged) {
            ota_remove_staged(staged_path);
        }
        (void)bsp_sdcard_ensure_dirs();
        sd_log_resume();
        return send_err(req, 500, "OTA 初始化失败（内存不足？）");
    }

    FILE *ota_file = staged ? fopen(staged_path, "rb") : NULL;
    if (staged && ota_file == NULL) {
        ESP_LOGE(TAG, "无法从 SD 卡读回固件 %s: %s", staged_path, strerror(errno));
        esp_ota_abort(handle);
        ota_remove_staged(staged_path);
        (void)bsp_sdcard_ensure_dirs();
        sd_log_resume();
        return send_err(req, 500, "无法从 SD 卡读回固件");
    }

    char *buf = heap_caps_malloc(WEB_OTA_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = heap_caps_malloc(WEB_OTA_CHUNK, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (buf == NULL) {
        if (ota_file != NULL) {
            fclose(ota_file);
        }
        esp_ota_abort(handle);
        if (staged) {
            ota_remove_staged(staged_path);
        }
        sd_log_resume();
        return send_err(req, 500, "OTA 缓冲分配失败");
    }
    int remaining = total;
    int timeouts = 0;
    int written = 0;
    const int64_t deadline_us = esp_timer_get_time() + 180LL * 1000000LL;

    while (remaining > 0) {
        if (esp_timer_get_time() > deadline_us) {
            err = ESP_ERR_TIMEOUT;
            break;
        }
        const int want = (remaining < WEB_OTA_CHUNK) ? remaining : WEB_OTA_CHUNK;
        int n;
        if (staged) {
            n = (int)fread(buf, 1, (size_t)want, ota_file);
        } else {
            n = httpd_req_recv(req, buf, want);
        }
        if (!staged && n == HTTPD_SOCK_ERR_TIMEOUT) {
            if (++timeouts < 10) {
                continue;
            }
            err = ESP_ERR_TIMEOUT;
            break;
        }
        if (n <= 0) {
            err = ESP_FAIL;
            break;
        }
        err = esp_ota_write(handle, buf, (size_t)n);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_ota_write 失败 @%d: %s", written, esp_err_to_name(err));
            break;
        }
        written += n;
        remaining -= n;
    }
    heap_caps_free(buf);
    if (ota_file != NULL && fclose(ota_file) != 0 && err == ESP_OK) {
        err = ESP_FAIL;
    }

    if (err == ESP_OK && remaining == 0) {
        err = esp_ota_end(handle);          /* 校验镜像头 + 完整性 */
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "镜像校验失败: %s", esp_err_to_name(err));
        } else {
            err = esp_ota_set_boot_partition(upd);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "切换启动分区失败: %s", esp_err_to_name(err));
            }
        }
        /* 启动分区已经切好，SD 上的暂存固件没用了：默认删掉释放空间。
         * ?keep=1 时保留（排障 / 复测"目标已存在"路径）。
         * 删除失败只告警（不影响 OTA 结果），下次 OTA 会覆盖写。 */
        if (err == ESP_OK && staged) {
            if (keep_staged) {
                ESP_LOGW(TAG, "OTA 成功，按 ?keep=1 保留 SD 暂存文件 %s", staged_path);
            } else {
                ota_remove_staged(staged_path);
            }
        }
    } else {
        esp_ota_abort(handle);
        if (staged) {
            ota_remove_staged(staged_path);     /* 失败也清掉，下次从头来 */
        }
    }

    if (err != ESP_OK) {
        /* 镜像校验/切分区失败时把暂存文件也清掉（成功分支已经处理过，
         * 这里的 remove 是幂等的：不存在时静默）。 */
        if (staged) {
            ota_remove_staged(staged_path);
        }
        /* 目录项丢失时补回来，供后续业务（ICS/日志/文件）继续用 */
        (void)bsp_sdcard_ensure_dirs();
        sd_log_resume();
        cJSON *resp = cJSON_CreateObject();
        if (resp != NULL) {
            cJSON_AddBoolToObject(resp, "ok", false);
            cJSON_AddNumberToObject(resp, "written", written);
            cJSON_AddStringToObject(resp, "error", esp_err_to_name(err));
            return send_json_obj(req, resp, 500);
        }
        return send_err(req, 500, "OTA 失败");
    }

    ESP_LOGI(TAG, "OTA 完成：%d 字节写入 %s，准备重启", written, upd->label);

    sd_log_resume();
    cJSON *resp = cJSON_CreateObject();
    if (resp != NULL) {
        cJSON_AddBoolToObject(resp, "ok", true);
        cJSON_AddNumberToObject(resp, "written", written);
        cJSON_AddStringToObject(resp, "partition", upd->label);
        if (staged) {
            /* 只在使用过 SD 暂存时出现：true 表示按 ?keep=1 保留了文件 */
            cJSON_AddBoolToObject(resp, "staged_kept", keep_staged);
            cJSON_AddBoolToObject(resp, "staged_from_tmp", staged_used_tmp);
        }
        (void)send_json_obj(req, resp, 200);
    }

    /* 给 TCP 一点时间把响应发出去，再重启 */
    vTaskDelay(pdMS_TO_TICKS(800));
    esp_restart();
    return ESP_OK;
}

/* ==========================================================================
 * POST /api/reboot
 * ========================================================================== */
static esp_err_t h_reboot(httpd_req_t *req)
{
    if (!web_auth_guard(req, true)) {
        return ESP_OK;
    }
    cJSON *resp = cJSON_CreateObject();
    if (resp == NULL) {
        return send_err(req, 500, "oom");
    }
    cJSON_AddBoolToObject(resp, "ok", true);
    (void)send_json_obj(req, resp, 200);
    ESP_LOGW(TAG, "网页触发重启");
    vTaskDelay(pdMS_TO_TICKS(400));
    esp_restart();
    return ESP_OK;
}

/* ==========================================================================
 * 启动 / 停止
 *
 * ★ URI 表就是唯一事实来源：max_uri_handlers 直接由表长度计算，
 *   注册失败会让启动明确失败，新增接口不能留下静默 404。
 * ========================================================================== */
static const httpd_uri_t s_uris[] = {
    { .uri = "/",              .method = HTTP_GET,  .handler = h_index,       .user_ctx = NULL },
    { .uri = "/index.html",    .method = HTTP_GET,  .handler = h_index,       .user_ctx = NULL },
    { .uri = "/favicon.ico",   .method = HTTP_GET,  .handler = h_favicon,     .user_ctx = NULL },
    { .uri = "/api/state",     .method = HTTP_GET,  .handler = h_state,       .user_ctx = NULL },
    { .uri = "/api/logs",      .method = HTTP_GET,  .handler = h_logs,        .user_ctx = NULL },
    { .uri = "/api/sched",     .method = HTTP_GET,  .handler = h_sched_get,   .user_ctx = NULL },
    { .uri = "/api/sched",     .method = HTTP_POST, .handler = h_sched_post,  .user_ctx = NULL },
    { .uri = "/api/host/status",.method = HTTP_POST, .handler = h_host_status_post, .user_ctx = NULL },
    { .uri = "/api/calendar/ics", .method = HTTP_GET, .handler = h_calendar_ics, .user_ctx = NULL },
    { .uri = "/api/calendar/ics", .method = HTTP_POST, .handler = h_calendar_ics, .user_ctx = NULL },
    { .uri = "/api/calendar/ics/import", .method = HTTP_POST, .handler = h_calendar_ics_import, .user_ctx = NULL },
    { .uri = "/api/file",      .method = HTTP_GET,  .handler = h_sd_file,     .user_ctx = NULL },
    { .uri = "/api/file",      .method = HTTP_POST, .handler = h_sd_file,     .user_ctx = NULL },
    { .uri = "/api/file",      .method = HTTP_DELETE, .handler = h_sd_file_delete, .user_ctx = NULL },
    { .uri = "/api/sd",        .method = HTTP_GET,  .handler = h_sd_info,     .user_ctx = NULL },
    { .uri = "/api/sd/log",    .method = HTTP_GET,  .handler = h_sd_log,      .user_ctx = NULL },
    { .uri = "/api/ota",       .method = HTTP_POST, .handler = h_ota_post,    .user_ctx = NULL },
    { .uri = "/api/config",    .method = HTTP_GET,  .handler = h_config_get,  .user_ctx = NULL },
    { .uri = "/api/config",    .method = HTTP_POST, .handler = h_config_post, .user_ctx = NULL },
    { .uri = "/api/quota",     .method = HTTP_GET,  .handler = h_quota_get,   .user_ctx = NULL },
    { .uri = "/api/quota",     .method = HTTP_POST, .handler = h_quota_post,  .user_ctx = NULL },
    { .uri = "/api/quota/refresh", .method = HTTP_POST, .handler = h_quota_refresh, .user_ctx = NULL },
    { .uri = "/api/utodo/config", .method = HTTP_GET,  .handler = h_utodo_config_get,  .user_ctx = NULL },
    { .uri = "/api/utodo/config", .method = HTTP_POST, .handler = h_utodo_config_post, .user_ctx = NULL },
    { .uri = "/api/utodo/pair",   .method = HTTP_POST, .handler = h_utodo_pair_post,   .user_ctx = NULL },
    { .uri = "/api/utodo/sync",   .method = HTTP_POST, .handler = h_utodo_sync_post,   .user_ctx = NULL },
    { .uri = "/api/utodo/mode",   .method = HTTP_POST, .handler = h_utodo_mode_post,   .user_ctx = NULL },
    { .uri = "/api/utodo/test_push", .method = HTTP_POST, .handler = h_utodo_test_push_post, .user_ctx = NULL },
    { .uri = "/api/proactive/config", .method = HTTP_GET,  .handler = h_proactive_config_get,  .user_ctx = NULL },
    { .uri = "/api/proactive/config", .method = HTTP_POST, .handler = h_proactive_config_post, .user_ctx = NULL },
    { .uri = "/api/proactive/brief",  .method = HTTP_POST, .handler = h_proactive_brief_post,  .user_ctx = NULL },
    { .uri = "/api/voice/config", .method = HTTP_GET,  .handler = h_voice_config_get,  .user_ctx = NULL },
    { .uri = "/api/voice/config", .method = HTTP_POST, .handler = h_voice_config_post, .user_ctx = NULL },
    { .uri = "/api/voice/clear",  .method = HTTP_POST, .handler = h_voice_clear_post,  .user_ctx = NULL },
    { .uri = "/api/voice/test_wake", .method = HTTP_POST, .handler = h_voice_test_wake_post, .user_ctx = NULL },
    { .uri = "/api/weather/test_alert", .method = HTTP_POST, .handler = h_weather_test_alert_post, .user_ctx = NULL },
    { .uri = "/api/reboot",    .method = HTTP_POST, .handler = h_reboot,      .user_ctx = NULL },
    { .uri = "/api/pmlock",    .method = HTTP_GET,  .handler = h_pmlock,      .user_ctx = NULL },
    { .uri = "/api/pmdump",    .method = HTTP_GET,  .handler = h_pmdump,      .user_ctx = NULL },
    { .uri = "/api/pmtest",    .method = HTTP_GET,  .handler = h_pmtest,      .user_ctx = NULL },
    { .uri = "/api/psrc",      .method = HTTP_GET,  .handler = h_psrc,        .user_ctx = NULL },
    { .uri = "/api/halt",      .method = HTTP_GET,  .handler = h_halt,        .user_ctx = NULL },
    { .uri = "/api/lsleeptest",.method = HTTP_GET,  .handler = h_lsleeptest,  .user_ctx = NULL },
    { .uri = "/api/wifi",      .method = HTTP_GET,  .handler = h_wifi,        .user_ctx = NULL },
    { .uri = "/api/ui",        .method = HTTP_GET,  .handler = h_ui,          .user_ctx = NULL },
    { .uri = "/api/wifiduty",  .method = HTTP_GET,  .handler = h_wifiduty,    .user_ctx = NULL },
    { .uri = "/api/lsleep",    .method = HTTP_GET,  .handler = h_lsleep,      .user_ctx = NULL },
};

#define WEB_URI_COUNT   (sizeof(s_uris) / sizeof(s_uris[0]))

esp_err_t web_server_start(uint16_t port)
{
    if (s_server != NULL) {
        return ESP_OK;
    }

    /* 令牌初始化失败不阻止公开状态页，但所有管理接口会返回 503。 */
    const esp_err_t tok_err = admin_token_init();
    if (tok_err != ESP_OK) {
        ESP_LOGE(TAG, "管理令牌初始化失败: %s（管理接口将不可用）",
                 esp_err_to_name(tok_err));
    }

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = port;
    cfg.max_uri_handlers = (uint16_t)WEB_URI_COUNT;
    cfg.max_open_sockets = WEB_MAX_OPEN_SOCKETS;
    cfg.lru_purge_enable = true;
    cfg.stack_size = WEB_TASK_STACK;
    /* ★ httpd 任务栈必须放在内部 RAM，不能放 PSRAM。
     *   IDF 6.1 在关闭 Flash cache 时会断言当前任务栈位于内部 DRAM
     *   （esp_cache_utils.c: s_task_stack_is_sane_when_cache_frozen()）。
     *   网页 OTA 的 esp_ota_begin() 要 mmap otadata、NVS 页回收要擦写 Flash，
     *   两者都会关 cache；栈在 PSRAM 时网页 OTA 必然 abort、NVS 写会复位。
     *   代价：WEB_TASK_STACK(8 KB) 内部 RAM，换来所有网页写 Flash 的接口可用。 */
    cfg.task_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.recv_wait_timeout = 10;
    cfg.send_wait_timeout = 10;

    /* 让任务管理器能算 httpd 的栈使用率 */
    power_model_note_stack("httpd", WEB_TASK_STACK);

    esp_err_t err = httpd_start(&s_server, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "启动失败: %s（端口 %u）", esp_err_to_name(err), (unsigned)port);
        s_server = NULL;
        return err;
    }

    for (size_t i = 0; i < WEB_URI_COUNT; i++) {
        const esp_err_t e = httpd_register_uri_handler(s_server, &s_uris[i]);
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "注册 %s 失败: %s（URI 槽位 %u/%u）",
                     s_uris[i].uri, esp_err_to_name(e),
                     (unsigned)i + 1, (unsigned)WEB_URI_COUNT);
            httpd_stop(s_server);
            s_server = NULL;
            return e;
        }
    }

    const char *ip = net_ip_string();
    ESP_LOGI(TAG, "内置网页已启动: http://%s/ （页面 %u 字节 gzip，%u 个 URI）",
             (ip != NULL && ip[0] != '\0') ? ip : "<设备IP>",
             web_index_gz_len, (unsigned)WEB_URI_COUNT);
    return ESP_OK;
}

void web_server_stop(void)
{
    if (s_server != NULL) {
        httpd_stop(s_server);
        s_server = NULL;
        ESP_LOGI(TAG, "内置网页已停止");
    }
}

bool web_server_running(void)
{
    return s_server != NULL;
}

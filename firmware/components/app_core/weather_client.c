/**
 * @file weather_client.c
 * @brief 和风天气拉取与解析（**Web API v1**）。
 *
 * ==========================================================================
 * ★ 为什么从 v7 换成 v1（这一版的主要改动）
 * ==========================================================================
 * 旧代码用的是城市版 v7 接口：
 *     GET /v7/weather/now?location={LocationID}
 *     GET /v7/weather/3d?location={LocationID}
 *     GET /v7/warning/now?location={LocationID}
 * 解析时找的是 `{"code":"200","now":{...}}` 这种结构。
 *
 * 实机上它返回了 HTTP 200、证书也验过了，但 rc=-5（JSON 解析失败）：
 * 说明**响应结构已经变了**（新版是 metadata + 结构化对象）。
 * 逐项核对官方文档（dev.qweather.com/docs）后确定现在的形态是：
 *
 *   实时天气  GET /weather/v1/current/{lat}/{lon}?lang=zh
 *   每日预报  GET /weather/v1/daily/{lat}/{lon}?days=3&lang=zh
 *   天气预警  GET /weatheralert/v1/current/{lat}/{lon}?lang=zh
 *
 *   · 路径参数是**经纬度**（不是 LocationID）；LocationID 走 GeoAPI 换坐标
 *   · 温度是对象：{"temperature":{"value":31.71,"unit":"°C"}}
 *   · 湿度是 0~1 的小数（要 ×100 才是百分比）
 *   · 天气现象是 {"condition":{"text":"少云","code":"102"}}
 *   · 风向是 {"wind":{"direction":{"compass":"sw"},"scale":3}}
 *   · 预警用 eventType.name / headline / expireTime / color.code
 *
 * 另外官方明确写了：**API 均使用 Gzip 压缩**，需要客户端解压。
 * 旧代码发了个空的 `accept-encoding` 想绕过压缩 —— 那个做法不可靠。
 * 现在交给 ESP-IDF 自带的自动解压（esp_http_client 默认开启，
 * 会自己发 Accept-Encoding: gzip 并透明解压）。
 *
 * ==========================================================================
 * 其它工程要点
 * ==========================================================================
 *   1. 三个接口串行请求。ESP32-S3 上并发收益不大，串行还能省 TLS 缓冲。
 *   2. 时间未同步时不做请求：TLS 证书校验需要正确时间，否则必然失败。
 *   3. 配置里的 host 允许带 `https://` 前缀（控制台页面上就带着），
 *      这里统一剥掉再拼——曾经因为没剥而拼出 `https://https://...`，
 *      全程静默失败，只表现为界面停在"等待天气数据"。
 */

/* 拼接和风天气请求 URL 的缓冲区大小。
   单独定义成常量，便于长度检查与 snprintf 使用同一个上限，
   使 GCC 能静态证明不会溢出（否则报 -Werror=format-truncation）。 */
#define WEATHER_URL_CAP 256

#include "weather_client.h"

#include "boot_trace.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "app_state.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "esp_tls_errors.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "security_util.h"

/* 和风 API Host 的 CA（由 tools/fetch_qweather_ca.py 生成）。
 * ★ 为什么必须有它：ESP-IDF 6.1 自带的 CA bundle（cacrt_all.pem，145 张根）
 *   不含 Let's Encrypt 新的 "ISRG Root YR"，而和风 2026 年已经切到那条链。
 *   只挂 crt_bundle 时表现为：
 *       esp-x509-crt-bundle: PSA signature verification failed (-141)
 *       esp-x509-crt-bundle: Certificate matched but signature verification failed
 *       weather: 请求失败 ... ESP_ERR_HTTP_CONNECT
 *   看起来像网络问题，实际是信任锚缺失。详见该头文件的说明。 */
#include "qweather_ca.h"

static const char *TAG = "weather";

#define RESP_BUF_SIZE   8192
#define HTTP_TIMEOUT_MS 12000

/* -------------------------------------------------------------------------- */
static app_config_t s_cfg;
static bool s_configured = false;
/** 挂起的新配置：由 apply_config() 写入，下一次 refresh 开始时才真正生效。 */
static app_config_t s_pending_cfg;
static bool s_cfg_dirty = false;
/** 保护 s_pending_cfg / s_cfg_dirty（httpd 写、net_task 读）。 */
static SemaphoreHandle_t s_cfg_mux = NULL;
static uint32_t s_last_duration_ms = 0;
static char s_last_api_code[8] = {0};

/* 复用同一个客户端配置，减少重复建连开销 */
static esp_http_client_handle_t s_client = NULL;

/** 最近一次 HTTP 状态码（0 = 没走到 HTTP 层）。失败原因里会带上它，
 *  这样才能区分"401 Key 不对"和"超时/连不上"。 */
static int s_last_http_status = 0;

/** 把 esp_http_client 的错误码翻成一句话（定义在文件末尾） */
static const char *http_err_text(esp_err_t err);

/** 丢弃旧客户端并重建（定义在 weather_client_init 之后） */
static void weather_client_reopen(void);

/* -------------------------------------------------------------------------- */
/** 简易响应累积缓冲 */
typedef struct {
    char  *buf;
    size_t len;
    size_t cap;
    bool   overflow;
    bool   gzip;      /**< 响应头 Content-Encoding: gzip */
} resp_t;

/* ==========================================================================
 * Gzip 解压
 *
 * ★ 这块是必须的，不是优化：和风官方文档明确写了
 *   「和风天气开发服务的 API 均使用 Gzip 进行了压缩」。
 *   而 **ESP-IDF 6.1 的 esp_http_client 已经不含任何 gzip 处理**
 *   （老版本的 `disable_auto_decompress` 选项在本版已删除，
 *     组件里也搜不到 accept-encoding / Content-Encoding 相关代码）。
 *   所以：
 *     · 请求头由我们自己发 `Accept-Encoding: gzip`；
 *     · 响应里的 `Content-Encoding: gzip` 由我们自己解；
 *     · 不解压的话，body 是二进制，cJSON 必然解析失败（rc=-5）。
 *
 *   实现用 ROM 里的 miniz（esp_rom/include/miniz.h 的 tinfl），
 *   不用额外组件、不增加 Flash 占用。
 *
 *   注意 gzip 有 10 字节头 + 8 字节尾（CRC32/ISIZE），
 *   而 TINFL_FLAG_PARSE_ZLIB_HEADER 只认 zlib 的 2 字节头，
 *   两者不兼容 —— 所以这里手动跳过 10 字节头，
 *   靠"解到 DONE"自然停住，尾部 8 字节不会被当成数据。
 * ========================================================================== */
#include "miniz.h"

#define GZIP_HDR_MIN 10

/**
 * @brief 把 gzip 流解成明文，写进 dst（可为 NULL，仅计算长度）。
 * @return true 表示成功。
 */
static bool gzip_inflate(const uint8_t *src, size_t src_len,
                         char *dst, size_t dst_cap, size_t *out_len)
{
    if (src == NULL || src_len <= GZIP_HDR_MIN || src[0] != 0x1F || src[1] != 0x8B) {
        ESP_LOGW(TAG, "不是 gzip 流（前两字节 %02X %02X）",
                 src ? src[0] : 0, src ? src[1] : 0);
        return false;
    }
    /* FLG 位 2（FEXTRA）会给头部加长度，这里按通用方式跳过 */
    size_t off = GZIP_HDR_MIN;
    const uint8_t flg = src[3];
    if (flg & 0x04) {                       /* FEXTRA */
        if (off + 2 > src_len) {
            return false;
        }
        const size_t xlen = (size_t)src[off] | ((size_t)src[off + 1] << 8);
        off += 2 + xlen;
    }
    if (flg & 0x08) {                       /* FNAME */
        while (off < src_len && src[off] != 0) {
            off++;
        }
        off++;
    }
    if (flg & 0x10) {                       /* FCOMMENT */
        while (off < src_len && src[off] != 0) {
            off++;
        }
        off++;
    }
    if (flg & 0x02) {                       /* FHCRC */
        off += 2;
    }
    if (off >= src_len) {
        return false;
    }

    /* 32KB 字典缓冲，必须保持有效直到解压结束（ROM 里的 tinfl 只在这里用） */
    uint8_t *dict = (uint8_t *)malloc(32768);
    if (dict == NULL) {
        ESP_LOGE(TAG, "gzip: 分配字典缓冲失败");
        return false;
    }

    /* ★ 用 tinfl_decompress_mem_to_mem()，并且 **flags = 0**。
     *
     *   这里踩过一个坑：最初写的是流式 tinfl_decompress() 循环，并且无条件带
     *   `TINFL_FLAG_HAS_MORE_INPUT`。那个标志的含义是"输入缓冲之后还有数据"，
     *   而我们整段响应已经全在内存里了 —— 置上它就等于告诉解压器"还没结束"，
     *   于是它一直等更多输入，返回 NEEDS_MORE_INPUT，解压永远不成功。
     *   整段解压要用 mem_to_mem + flags=0（一次性、完整输入）。
     * ------------------------------------------------------------------ */
    const size_t produced = tinfl_decompress_mem_to_mem(
        dict, 32768, src + off, src_len - off, 0);

    bool ok = (produced != (size_t)-1 && produced > 0);
    if (!ok) {
        ESP_LOGW(TAG, "gzip: 解压失败（输入 %u 字节）", (unsigned)(src_len - off));
    } else if (dst != NULL) {
        /* ★ 容量约定：dst_cap **包含**结尾 '\0' 的位置。
         *   明文长度 >= dst_cap 时不能写 NUL，必须按失败处理；
         *   否则调用方 out[plain_len] = '\0' 会越界一个字节。
         *   这里刻意不用 >：produced == dst_cap 同样放不下 NUL。 */
        if (!sec_plain_fits(produced, dst_cap)) {
            ESP_LOGW(TAG, "gzip: 解压结果 %u 字节，放不下 %u 字节缓冲（含结尾 NUL）",
                     (unsigned)produced, (unsigned)dst_cap);
            ok = false;
        } else {
            memcpy(dst, dict, produced);
            dst[produced] = '\0';
            if (out_len) {
                *out_len = produced;
            }
        }
    } else if (out_len) {
        *out_len = produced;
    }

    free(dict);
    return ok;
}

/* --------------------------------------------------------------------------
 * 排障用：把响应体开头打到日志。
 *
 * 为什么值得留一条：和风在这几年里改过两次响应结构
 * （`{"code":"200","now":{...}}` → v1 的 `{"metadata":...,"days":[...]}`），
 * 而**结构不匹配的症状是 JSON 解析失败**（rc=-5），
 * 看起来像"网络坏了/Key 无效"，实际上 HTTP 200、证书也验过了。
 * 没有这一行，就只能靠猜。
 *
 * 只打前 320 字节，且只在解析失败时调用，不会刷屏、也不会泄露整段响应。
 * -------------------------------------------------------------------------- */
static void log_body_head(const char *tag, const char *json)
{
    if (json == NULL) {
        ESP_LOGW(TAG, "%s: 响应为空", tag);
        return;
    }
    ESP_LOGW(TAG, "%s 响应前 320 字节: %.320s", tag, json);
}

static esp_err_t http_event_cb(esp_http_client_event_t *evt)
{
    resp_t *r = (resp_t *)evt->user_data;

    switch (evt->event_id) {
    case HTTP_EVENT_ON_HEADER:
        /* 记下 Content-Encoding：服务端返回 gzip 时，body 是二进制，
         * 必须解压后才能交给 cJSON（和风的 API 默认就是 gzip）。 */
        if (r != NULL && evt->header_key != NULL && evt->header_value != NULL &&
            strcasecmp(evt->header_key, "Content-Encoding") == 0) {
            r->gzip = (strcasecmp(evt->header_value, "gzip") == 0);
            ESP_LOGD(TAG, "响应 Content-Encoding: %s", evt->header_value);
        }
        break;

    case HTTP_EVENT_ON_DATA:
        if (r == NULL || evt->data == NULL || evt->data_len <= 0) {
            break;
        }
        if (r->len + (size_t)evt->data_len + 1 >= r->cap) {
            r->overflow = true;
            break;
        }
        memcpy(r->buf + r->len, evt->data, (size_t)evt->data_len);
        r->len += (size_t)evt->data_len;
        r->buf[r->len] = '\0';
        break;

    case HTTP_EVENT_ON_FINISH:
    case HTTP_EVENT_DISCONNECTED:
    default:
        break;
    }
    return ESP_OK;
}

/* --------------------------------------------------------------------------
 * 取"纯主机名"：把配置里可能带的 scheme 与结尾的 '/' 去掉。
 *
 * ★ 这里踩过一个很贵的坑：和风控制台给的 API Host 形如
 *      n92k5qhnmh.re.qweatherapi.com
 *   但用户把它连同 `https://` 一起填进 menuconfig / NVS 也是完全自然的
 *   （控制台页面上就带着）。而本文件以前是
 *      snprintf(url, ..., "https://%.180s%.60s", host, path)
 *   直接拼的 —— 于是 host 里再带 scheme 时就拼出了
 *      https://https://n92k5qhnmh.re.qweatherapi.com/v7/weather/now
 *   esp_http_client 把 "https" 当成主机名去解析，DNS 必然失败，
 *   表现为"界面永远等待天气数据"，而日志里只有一句含义模糊的请求失败。
 *
 * 现在统一在这里剥掉 scheme，两种填法都能用。
 * -------------------------------------------------------------------------- */
static const char *host_without_scheme(const char *host, char *buf, size_t cap)
{
    if (host == NULL || buf == NULL || cap == 0) {
        return "";
    }
    /* 防线之二（主防线是网页写配置时的校验）：Host 里不允许 userinfo、
     * 路径、端口或非 HTTPS scheme，避免把 API Key 发到任意地址。 */
    if (!sec_host_is_valid(host)) {
        ESP_LOGE(TAG, "天气 Host 非法（只允许域名，可选 https:// 前缀）");
        buf[0] = '\0';
        return buf;
    }
    const char *p = host;
    if (strncasecmp(p, "https://", 8) == 0) {
        p += 8;
    }
    /* 用 strlcpy 而不是 snprintf(buf, cap, "%s", p)：
       cap 是运行期参数，GCC 的 -Wformat-truncation 无法证明它够大，
       每次改调用点都会报"可能截断"。语义上两者等价（都保证 '\0'）。 */
    (void)strlcpy(buf, p, cap);
    /* 去掉结尾的 '/'（用户可能填成 "host/"） */
    size_t n = strlen(buf);
    while (n > 0 && buf[n - 1] == '/') {
        buf[--n] = '\0';
    }
    return buf;
}

/* --------------------------------------------------------------------------
 * 发起一次 GET，把 body 收进 caller 提供的缓冲区。
 * -------------------------------------------------------------------------- */
static weather_err_t http_get_json(const char *path_query, char *out, size_t out_cap,
                                   size_t *out_len)
{
    if (s_client == NULL) {
        return WEATHER_ERR_HTTP;
    }

    char host[192];
    (void)host_without_scheme(s_cfg.qweather_host, host, sizeof(host));
    if (host[0] == '\0') {
        return WEATHER_ERR_NO_CONFIG;
    }

    if (strlen(host) > 128 || strlen(path_query) > 110 ||
        strlen(host) + strlen(path_query) + 16 > WEATHER_URL_CAP) {
        ESP_LOGE(TAG, "URL 过长");
        return WEATHER_ERR_HTTP;
    }

    char url[WEATHER_URL_CAP];
    snprintf(url, sizeof(url), "https://%.128s%.110s", host, path_query);

    resp_t r = { .buf = out, .len = 0, .cap = out_cap, .overflow = false, .gzip = false };
    out[0] = '\0';

    esp_http_client_set_url(s_client, url);
    esp_http_client_set_user_data(s_client, &r);

    const esp_err_t err = esp_http_client_perform(s_client);
    esp_http_client_set_user_data(s_client, NULL);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "请求失败 %s: %s（%s）", url, esp_err_to_name(err),
                 http_err_text(err));

        const int sock_errno = esp_http_client_get_errno(s_client);
        if (sock_errno != 0) {
            ESP_LOGW(TAG, "  底层 errno=%d", sock_errno);
        }

        /* ★ 失败后一定要把连接关掉。
         *
         * esp_http_client 在 "读响应头失败" 分支里**不会**自己 close
         * （见 IDF 的 esp_http_client_perform：只有 errno == ENOTCONN 才关），
         * 于是这条坏连接会被下一次请求继续复用，每次都报同样的错 ——
         * 表现就是"一失败就再也连不上，只有重启能恢复"。 */
        esp_http_client_close(s_client);

        if (err == (ESP_ERR_ESP_TLS_BASE + 0x04)) {
            return WEATHER_ERR_TLS;
        }
        return WEATHER_ERR_HTTP;
    }

    const int status = esp_http_client_get_status_code(s_client);
    s_last_http_status = status;
    if (status != 200) {
        ESP_LOGW(TAG, "HTTP %d: %s", status, url);
        return WEATHER_ERR_HTTP;
    }
    if (r.overflow) {
        ESP_LOGW(TAG, "响应超出缓冲区 (%u 字节)，已截断", (unsigned)out_cap);
        return WEATHER_ERR_PARSE;
    }
    if (r.len == 0) {
        ESP_LOGW(TAG, "响应体为空");
        return WEATHER_ERR_PARSE;
    }

    /* ---- gzip 解压（和风的 API 默认返回 gzip，见文件头的说明）----
     *
     * ★ 判据用**魔数**（0x1F 0x8B）而不是只看 Content-Encoding 头：
     *   实测 ESP-IDF 6.1 不会把响应头通过 HTTP_EVENT_ON_HEADER 报上来
     *   （关掉重定向/自动解压后它连头都不解析），只看头会漏判，
     *   表现为 body 里是一堆二进制、cJSON 直接失败（rc=-5）。
     *   官方文档说 API 均使用 gzip，所以按魔数判定是安全且更可靠的。
     * ------------------------------------------------------------------ */
    if (r.gzip || (r.len >= 2 && (uint8_t)out[0] == 0x1F && (uint8_t)out[1] == 0x8B)) {
        /* 解压结果一定比压缩流短，所以可以**就地**解到同一块缓冲里 */
        size_t plain_len = 0;
        if (!gzip_inflate((const uint8_t *)out, r.len, out, out_cap, &plain_len)) {
            ESP_LOGW(TAG, "gzip 解压失败 (%u 字节压缩数据)", (unsigned)r.len);
            return WEATHER_ERR_PARSE;
        }
        r.len = plain_len;
        out[plain_len] = '\0';
    }

    if (out_len) {
        *out_len = r.len;
    }
    ESP_LOGD(TAG, "GET %s -> %u 字节", url, (unsigned)r.len);

    /* 默认（INFO/WARN 级）也把响应体开头打出来。
     * 理由：和风改过响应结构，而"结构变了"的症状恰好是
     * **JSON 解析失败**（rc=-5）—— 看起来像网络问题，实际是字段搬家了。
     * 不看到 body 就只能靠猜。这里只在首包打，量很小。 */
    log_body_head(path_query, out);
    return WEATHER_OK;
}

/* --------------------------------------------------------------------------
 * 取 JSON 里的 "code" 字段（和风业务状态码，字符串 "200" 为成功）
 * -------------------------------------------------------------------------- */
static bool check_api_code(const cJSON *root)
{
    const cJSON *code = cJSON_GetObjectItemCaseSensitive(root, "code");
    if (!cJSON_IsString(code) || code->valuestring == NULL) {
        /* 新版 v1 接口用 metadata + 数组，没有 code 字段，视为成功 */
        return true;
    }
    snprintf(s_last_api_code, sizeof(s_last_api_code), "%s", code->valuestring);
    if (strcmp(code->valuestring, "200") != 0) {
        ESP_LOGW(TAG, "和风返回 code=%s", code->valuestring);
        return false;
    }
    return true;
}

/* 安全取字符串字段 */
static const char *jstr(const cJSON *obj, const char *key)
{
    const cJSON *it = cJSON_GetObjectItemCaseSensitive(obj, key);
    return (cJSON_IsString(it) && it->valuestring) ? it->valuestring : NULL;
}


static void copy_utf8_safe(char *dst, size_t dst_len, const char *src)
{
    if (dst == NULL || dst_len == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    while (src[i] != '\0') {
        const unsigned char c = (unsigned char)src[i];
        size_t n = 1;
        if ((c & 0xE0u) == 0xC0u) {
            n = 2;
        } else if ((c & 0xF0u) == 0xE0u) {
            n = 3;
        } else if ((c & 0xF8u) == 0xF0u) {
            n = 4;
        }
        if (i + n >= dst_len) {
            break;
        }
        bool ok = true;
        for (size_t k = 1; k < n; k++) {
            if (((unsigned char)src[i + k] & 0xC0u) != 0x80u) {
                ok = false;
                break;
            }
        }
        if (!ok) {
            n = 1;
        }
        for (size_t k = 0; k < n; k++) {
            dst[i + k] = src[i + k];
        }
        i += n;
    }
    dst[i] = '\0';
}

static void jcopy(char *dst, size_t dst_len, const cJSON *obj, const char *key, const char *fallback)
{
    const char *s = jstr(obj, key);
    copy_utf8_safe(dst, dst_len, s ? s : (fallback ? fallback : ""));
}

/* --------------------------------------------------------------------------
 * v1 的数值是**嵌套对象**：{"temperature":{"value":31.71,"unit":"°C"}}
 * 为了方便，这里提供几个"接受两种形态"的取值器：
 *   · v1 形态：{obj}.{key}.value  （number）
 *   · 旧 v7 形态：{obj}.{key}     （string，如 "31"）
 * 两种都认，接口再改也不会因为一处取值就整体失败。
 * -------------------------------------------------------------------------- */
static bool jnum_at(const cJSON *node, double *out)
{
    if (node == NULL) {
        return false;
    }
    if (cJSON_IsNumber(node)) {
        *out = node->valuedouble;
        return true;
    }
    if (cJSON_IsString(node) && node->valuestring) {
        *out = atof(node->valuestring);
        return true;
    }
    if (cJSON_IsObject(node)) {
        const cJSON *v = cJSON_GetObjectItemCaseSensitive(node, "value");
        return jnum_at(v, out);
    }
    return false;
}

/** 取 {obj}.{key}（自动下钻 .value），四舍五入成整数。 */
static int jval_int(const cJSON *obj, const char *key, int fallback)
{
    double d = 0;
    if (jnum_at(cJSON_GetObjectItemCaseSensitive(obj, key), &d)) {
        return (int)(d < 0 ? d - 0.5 : d + 0.5);
    }
    return fallback;
}

/** 取 {obj}.{key}（自动下钻 .value），保留小数。 */
static double jval_double(const cJSON *obj, const char *key, double fallback)
{
    double d = 0;
    if (jnum_at(cJSON_GetObjectItemCaseSensitive(obj, key), &d)) {
        return d;
    }
    return fallback;
}

/**
 * 湿度：v1 是 0~1 的小数，v7 是 "69"（百分比）。
 * 靠值域区分：<= 1.0 视为比例，否则已是百分比。
 */
static int jval_humidity(const cJSON *obj, const char *key, int fallback)
{
    double d = 0;
    if (!jnum_at(cJSON_GetObjectItemCaseSensitive(obj, key), &d)) {
        return fallback;
    }
    int pct = (int)(d * 100.0 + 0.5);
    return (pct <= 100 && d <= 1.0) ? pct : (int)(d + 0.5);
}

/** 取嵌套对象的字符串：{obj}.{p1}.{p2} */
static const char *jnested_str(const cJSON *obj, const char *p1, const char *p2)
{
    const cJSON *o = cJSON_GetObjectItemCaseSensitive(obj, p1);
    return cJSON_IsObject(o) ? jstr(o, p2) : NULL;
}

/** 取三层嵌套对象的字符串：{obj}.{p1}.{p2}.{p3}（如 wind.direction.compass） */
static const char *jnested2_str(const cJSON *obj, const char *p1, const char *p2, const char *p3)
{
    const cJSON *o1 = cJSON_GetObjectItemCaseSensitive(obj, p1);
    const cJSON *o2 = cJSON_IsObject(o1) ? cJSON_GetObjectItemCaseSensitive(o1, p2) : NULL;
    if (cJSON_IsObject(o2)) {
        return jstr(o2, p3);
    }
    return cJSON_IsObject(o1) ? jstr(o1, p3) : NULL;
}

/** 将 ISO-8601 时间（含 Z 或 ±HH:MM）转换为本地时区 YYYY-MM-DD，避免 UTC 跨日偏移 */
static void iso_to_local_date(const char *iso, char *out, size_t cap)
{
    if (iso == NULL || out == NULL || cap == 0) {
        return;
    }
    out[0] = '\0';
    int y = 0, m = 0, d = 0, hh = 0, mm = 0, ss = 0;
    int consumed = 0;
    if (sscanf(iso, "%4d-%2d-%2dT%2d:%2d:%2d%n", &y, &m, &d, &hh, &mm, &ss, &consumed) < 5) {
        ss = 0;
        consumed = 0;
        if (sscanf(iso, "%4d-%2d-%2dT%2d:%2d%n", &y, &m, &d, &hh, &mm, &consumed) < 5) {
            if (strlen(iso) >= 10) {
                (void)snprintf(out, cap, "%.10s", iso);
            }
            return;
        }
    }
    if (m < 1 || m > 12 || d < 1 || d > 31 || hh < 0 || hh > 23 || mm < 0 || mm > 59) {
        if (strlen(iso) >= 10) {
            (void)snprintf(out, cap, "%.10s", iso);
        }
        return;
    }
    const char *tz = iso + consumed;
    if (*tz == '.') {
        tz++;
        while (*tz >= '0' && *tz <= '9') {
            tz++;
        }
    }
    int offset_sec = 0;
    bool has_tz = false;
    if (*tz == 'Z' || *tz == 'z') {
        has_tz = true;
    } else if (*tz == '+' || *tz == '-') {
        int oh = 0, om = 0;
        if (sscanf(tz + 1, "%2d:%2d", &oh, &om) == 2 || sscanf(tz + 1, "%2d%2d", &oh, &om) == 2) {
            offset_sec = (oh * 60 + om) * 60;
            if (*tz == '-') {
                offset_sec = -offset_sec;
            }
            has_tz = true;
        }
    }
    if (!has_tz) {
        (void)snprintf(out, cap, "%04d-%02d-%02d", y, m, d);
        return;
    }
    int y_adj = y - (m <= 2);
    const int era = (y_adj >= 0 ? y_adj : y_adj - 399) / 400;
    const unsigned yoe = (unsigned)(y_adj - era * 400);
    const unsigned doy = (153u * (unsigned)(m + (m > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)d - 1u;
    const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    const int64_t days = (int64_t)era * 146097LL + (int64_t)doe - 719468LL;
    const time_t utc = (time_t)(days * 86400LL + (int64_t)hh * 3600LL +
                                (int64_t)mm * 60LL + (int64_t)ss - (int64_t)offset_sec);
    struct tm lt;
    if (localtime_r(&utc, &lt) != NULL) {
        const unsigned ly = (unsigned)((lt.tm_year + 1900 >= 0 && lt.tm_year + 1900 <= 9999)
                                           ? (lt.tm_year + 1900)
                                           : y);
        const unsigned lm = (unsigned)((lt.tm_mon >= 0 && lt.tm_mon <= 11) ? (lt.tm_mon + 1) : m);
        const unsigned ld = (unsigned)((lt.tm_mday >= 1 && lt.tm_mday <= 31) ? lt.tm_mday : d);
        (void)snprintf(out, cap, "%04u-%02u-%02u", ly % 10000u, lm % 100u, ld % 100u);
    } else {
        (void)snprintf(out, cap, "%04u-%02u-%02u",
                       (unsigned)y % 10000u, (unsigned)m % 100u, (unsigned)d % 100u);
    }
}

/** 取嵌套对象里的数值：{obj}.{p1}.{p2}（自动下钻 .value） */
static int jnested_int(const cJSON *obj, const char *p1, const char *p2, int fallback)
{
    const cJSON *o = cJSON_GetObjectItemCaseSensitive(obj, p1);
    return cJSON_IsObject(o) ? jval_int(o, p2, fallback) : fallback;
}

/**
 * @brief 取嵌套对象里的百分比：{obj}.{p1}.{p2}。
 *
 * v1 的 daytime.precipitation.probability 是 0~1 的小数（0.53），
 * v7 的 pop 是 "53" 这种百分比字符串；jval_humidity() 两种都能认。
 */
static int jnested_pct(const cJSON *obj, const char *p1, const char *p2, int fallback)
{
    const cJSON *o = cJSON_GetObjectItemCaseSensitive(obj, p1);
    if (!cJSON_IsObject(o)) {
        return fallback;
    }
    return jval_humidity(o, p2, fallback);
}

/** 和风的方位代码（"sw"）转中文风向，UI 直接用。 */
static const char *compass_to_cn(const char *c)
{
    static const struct { const char *code; const char *cn; } M[] = {
        {"n", "北风"},     {"nne", "东北偏北"}, {"ne", "东北风"},
        {"ene", "东北偏东"}, {"e", "东风"},     {"ese", "东南偏东"},
        {"se", "东南风"},  {"sse", "东南偏南"}, {"s", "南风"},
        {"ssw", "西南偏南"}, {"sw", "西南风"},  {"wsw", "西南偏西"},
        {"w", "西风"},     {"wnw", "西北偏西"}, {"nw", "西北风"},
        {"nnw", "西北偏北"}, {"vrb", "风向不定"}, {"none", ""},
    };
    if (c == NULL) {
        return "";
    }
    for (size_t i = 0; i < sizeof(M) / sizeof(M[0]); i++) {
        if (strcmp(c, M[i].code) == 0) {
            return M[i].cn;
        }
    }
    return "";
}

/* ==========================================================================
 * 三个接口的解析（Web API v1）
 * ========================================================================== */

static weather_err_t parse_now(const char *json, app_weather_t *w)
{
    cJSON *root = cJSON_Parse(json);
    if (root == NULL) {
        return WEATHER_ERR_PARSE;
    }

    weather_err_t rc = WEATHER_ERR_PARSE;

    /* v1 的实时天气**顶层就是数据本身**（没有 "now" 包装）：
     *   {"metadata":{...},"condition":{...},"temperature":{...},...}
     * 这里先试 v1，失败再回退试 v7 的 "now" 包装 —— 两种都能吃。 */
    const cJSON *now = root;
    if (cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(root, "now"))) {
        now = cJSON_GetObjectItemCaseSensitive(root, "now");   /* v7 兼容 */
    }

    if (check_api_code(root) &&
        cJSON_IsObject(cJSON_GetObjectItemCaseSensitive(now, "temperature"))) {
        /* 温度类都是 {"value":31.71,"unit":"°C"} */
        w->now.temp       = (int16_t)jval_int(now, "temperature", 0);
        w->now.feels_like = (int16_t)jval_int(now, "feelsLike", 0);
        w->now.humidity   = (int16_t)jval_humidity(now, "humidity", 0);
        w->now.pressure   = (int16_t)jval_int(now, "pressure", 0);

        /* 能见度 v1 单位是米，界面要 km */
        w->now.vis = (int16_t)(jval_double(now, "visibility", 0) / 1000.0 + 0.5);

        /* 风：{"wind":{"direction":{"compass":"sw"},"scale":3}} */
        w->now.wind_scale = (int16_t)jnested_int(now, "wind", "scale", 0);
        snprintf(w->now.wind_dir, sizeof(w->now.wind_dir), "%s",
                 compass_to_cn(jnested2_str(now, "wind", "direction", "compass")));

        /* 天气现象：{"condition":{"text":"少云","code":"102"}} */
        const char *text = jnested_str(now, "condition", "text");
        const char *icon = jnested_str(now, "condition", "code");
        snprintf(w->now.text, sizeof(w->now.text), "%s", text ? text : "");
        snprintf(w->now.icon, sizeof(w->now.icon), "%s", icon ? icon : "999");

        w->now.valid = true;
        rc = WEATHER_OK;
    } else if (check_api_code(root)) {
        /* 回退：老 v7 扁平结构 */
        const cJSON *o = cJSON_GetObjectItemCaseSensitive(root, "now");
        if (cJSON_IsObject(o)) {
            w->now.temp       = (int16_t)jval_int(o, "temp", 0);
            w->now.feels_like = (int16_t)jval_int(o, "feelsLike", 0);
            w->now.humidity   = (int16_t)jval_humidity(o, "humidity", 0);
            w->now.wind_scale = (int16_t)jval_int(o, "windScale", 0);
            w->now.pressure   = (int16_t)jval_int(o, "pressure", 0);
            w->now.vis        = (int16_t)jval_int(o, "vis", 0);
            jcopy(w->now.text, sizeof(w->now.text), o, "text", "");
            jcopy(w->now.icon, sizeof(w->now.icon), o, "icon", "999");
            jcopy(w->now.wind_dir, sizeof(w->now.wind_dir), o, "windDir", "");
            w->now.valid = true;
            rc = WEATHER_OK;
        }
    }
    if (rc != WEATHER_OK) {
        log_body_head("实时天气", json);
    }
    cJSON_Delete(root);
    return rc;
}

/**
 * @brief 解析每日预报。
 *
 * v1：GET /weather/v1/daily/{lat}/{lon}?days=N
 *   {"metadata":..., "days":[{ "forecastStartTime":"2024-08-10T22:00Z",
 *      "temperatureMax":{"value":29.94}, "temperatureMin":{...},
 *      "daytime":{"condition":{"text":"小雨","code":"305"},
 *                 "wind":{"direction":{"compass":"w"},"scale":2},
 *                 "humidity":0.52},
 *      "nighttime":{...} }]}
 *
 * ⚠ 注意 v1 **没有 fxDate 字段**，日期要从 forecastStartTime 的 ISO 串里切
 *   （"2024-08-11T05:00Z" → "2024-08-11"）。这是结构变更里最容易漏的一处。
 */
static weather_err_t parse_daily3(const char *json, app_weather_t *w)
{
    cJSON *root = cJSON_Parse(json);
    if (root == NULL) {
        return WEATHER_ERR_PARSE;
    }

    weather_err_t rc = WEATHER_ERR_PARSE;
    if (!check_api_code(root)) {
        log_body_head("三日预报", json);
        cJSON_Delete(root);
        return WEATHER_ERR_API;
    }

    /* v1 用 "days"，v7 用 "daily" */
    const cJSON *list = cJSON_GetObjectItemCaseSensitive(root, "days");
    bool v1 = true;
    if (!cJSON_IsArray(list)) {
        list = cJSON_GetObjectItemCaseSensitive(root, "daily");
        v1 = false;
    }

    if (cJSON_IsArray(list)) {
        uint8_t i = 0;
        const cJSON *day = NULL;
        cJSON_ArrayForEach(day, list) {
            if (i >= WEATHER_DAYS_MAX) {
                break;
            }
            weather_day_t *d = &w->days[i];

            if (v1) {
                /* 日期：将 UTC forecastStartTime 按本地时区转换后再格式化为 YYYY-MM-DD */
                const char *t = jstr(day, "forecastStartTime");
                if (t != NULL && t[0] != '\0') {
                    iso_to_local_date(t, d->date, sizeof(d->date));
                } else {
                    d->date[0] = '\0';
                }
                d->temp_max = (int16_t)jval_int(day, "temperatureMax", 0);
                d->temp_min = (int16_t)jval_int(day, "temperatureMin", 0);
                d->uv_index = (int16_t)jval_int(day, "uvIndexMax", 0);

                const cJSON *dt = cJSON_GetObjectItemCaseSensitive(day, "daytime");
                const cJSON *nt = cJSON_GetObjectItemCaseSensitive(day, "nighttime");
                if (cJSON_IsObject(dt)) {
                    snprintf(d->text_day, sizeof(d->text_day), "%s",
                             jnested_str(dt, "condition", "text") ?: "");
                    snprintf(d->icon_day, sizeof(d->icon_day), "%s",
                             jnested_str(dt, "condition", "code") ?: "999");
                    snprintf(d->wind_dir, sizeof(d->wind_dir), "%s",
                             compass_to_cn(jnested2_str(dt, "wind", "direction", "compass")));
                    d->wind_scale = (int16_t)jnested_int(dt, "wind", "scale", 0);
                    d->humidity = (int16_t)jval_humidity(dt, "humidity", 0);
                    /* 降水概率：0.53 → 53 */
                    d->pop = (int16_t)jnested_pct(dt, "precipitation", "probability", 0);
                }
                if (cJSON_IsObject(nt)) {
                    snprintf(d->text_night, sizeof(d->text_night), "%s",
                             jnested_str(nt, "condition", "text") ?: "");
                    snprintf(d->icon_night, sizeof(d->icon_night), "%s",
                             jnested_str(nt, "condition", "code") ?: "999");
                }
            } else {
                /* 老 v7 扁平结构 */
                jcopy(d->date, sizeof(d->date), day, "fxDate", "");
                {
                    const char *pop_s = jstr(day, "pop");
                    d->pop = (pop_s != NULL) ? (int16_t)atoi(pop_s) : 0;
                }
                d->temp_max = (int16_t)jval_int(day, "tempMax", 0);
                d->temp_min = (int16_t)jval_int(day, "tempMin", 0);
                d->humidity = (int16_t)jval_humidity(day, "humidity", 0);
                d->uv_index = (int16_t)jval_int(day, "uvIndex", 0);
                jcopy(d->text_day, sizeof(d->text_day), day, "textDay", "");
                jcopy(d->text_night, sizeof(d->text_night), day, "textNight", "");
                jcopy(d->icon_day, sizeof(d->icon_day), day, "iconDay", "999");
                jcopy(d->icon_night, sizeof(d->icon_night), day, "iconNight", "999");
                jcopy(d->wind_dir, sizeof(d->wind_dir), day, "windDirDay", "");
                const char *ws = jstr(day, "windScaleDay");
                if (ws) {
                    const char *dash = strchr(ws, '-');
                    d->wind_scale = (int16_t)(dash ? atoi(dash + 1) : atoi(ws));
                }
            }

            /* 星期由日期推出来（和风不给星期） */
            if (d->date[0] != '\0') {
                app_state_date_to_weekday(d->date, d->weekday, sizeof(d->weekday));
            }
            i++;
        }
        w->day_count = i;
        rc = (i > 0) ? WEATHER_OK : WEATHER_ERR_PARSE;
    }

    if (rc != WEATHER_OK) {
        log_body_head("三日预报", json);
    }
    cJSON_Delete(root);
    return rc;
}

static weather_err_t parse_warning(const char *json, app_weather_t *w)
{
    cJSON *root = cJSON_Parse(json);
    if (root == NULL) {
        return WEATHER_ERR_PARSE;
    }

    weather_err_t rc = WEATHER_OK;   /* 无预警也是正常情况 */
    w->alert_count = 0;

    if (check_api_code(root)) {
        /* v1 用 "alerts"，v7 用 "warning"；且 v1 没有预警时
         * metadata.zeroResult=true 而 alerts 为空数组 —— 属于正常情况。 */
        const cJSON *list = cJSON_GetObjectItemCaseSensitive(root, "alerts");
        if (!cJSON_IsArray(list)) {
            list = cJSON_GetObjectItemCaseSensitive(root, "warning");
        }
        if (cJSON_IsArray(list)) {
            uint8_t i = 0;
            const cJSON *item = NULL;
            cJSON_ArrayForEach(item, list) {
                if (i >= WEATHER_ALERT_MAX) {
                    break;
                }
                weather_alert_t *a = &w->alerts[i];
                memset(a, 0, sizeof(*a));

                /* 标题：v1 是 headline；v7 是 title */
                jcopy(a->title, sizeof(a->title), item, "headline", "");
                if (a->title[0] == '\0') {
                    jcopy(a->title, sizeof(a->title), item, "title", "");
                }
                /* 事件类型：v1 是 eventType.name */
                const char *evt = jnested_str(item, "eventType", "name");
                if (evt != NULL) {
                    copy_utf8_safe(a->type, sizeof(a->type), evt);
                } else {
                    jcopy(a->type, sizeof(a->type), item, "type", "");
                }
                /* 颜色：v1 是 color.code；统一转小写兼容 v7 的首字母大写 severityColor */
                const char *col = jnested_str(item, "color", "code");
                if (col != NULL) {
                    copy_utf8_safe(a->color, sizeof(a->color), col);
                } else {
                    jcopy(a->color, sizeof(a->color), item, "color", "");
                    if (a->color[0] == '\0') {
                        jcopy(a->color, sizeof(a->color), item, "severityColor", "blue");
                    }
                }
                for (size_t k = 0; a->color[k] != '\0'; k++) {
                    a->color[k] = (char)tolower((unsigned char)a->color[k]);
                }
                jcopy(a->severity, sizeof(a->severity), item, "severity", "");
                jcopy(a->expire, sizeof(a->expire), item, "expireTime", "");

                /* cancel 性质的预警已经失效，不计入 */
                const char *mt = jnested_str(item, "messageType", "code");
                const bool cancelled = (mt != NULL && strcasecmp(mt, "cancel") == 0);

                a->active = !cancelled &&
                            ((a->title[0] != '\0') || (a->type[0] != '\0'));
                if (a->active) {
                    i++;
                }
            }
            w->alert_count = i;
        }
    } else {
        rc = WEATHER_ERR_API;
    }

    if (rc != WEATHER_OK) {
        log_body_head("天气预警", json);
    }
    cJSON_Delete(root);
    return rc;
}

/* ==========================================================================
 * 对外接口
 * ========================================================================== */
/* ==========================================================================
 * 位置解析：LocationID / "lat,lon"  →  "lat,lon"
 *
 * v1 接口的路径参数是经纬度，而配置里更常见的是和风的 LocationID
 * （如珠海的 101281601）。所以这里做一次归一化：
 *   · "lat,lon"（含逗号）           → 直接用，无需网络
 *   · 纯数字 LocationID             → GET /geo/v2/city/lookup?location=<id>
 *                                     取返回里第一条的 lat/lon
 * 结果缓存在静态变量里：LocationID 不会变，没必要每次刷新都查一遍。
 * ========================================================================== */
static char s_latlon[32] = {0};

/** 服务端认定的地名（GeoAPI location[0].name），供界面显示。
 *  为空时界面上回退到配置里的城市名。 */
static char s_city_from_api[24] = {0};

/**
 * @brief 把 "lat,lon" 拆成两段，供 v1 的路径参数使用。
 *
 * ★ v1 的路径是 `/weather/v1/current/{latitude}/{longitude}` ——
 *   纬度和经度是**两段独立的路径参数**，不是 `lat,lon` 一个参数。
 *   写成逗号形式会直接 404（实测：HTTP 404），
 *   而日志里只看得到 404，很容易误判成"接口没了/没权限"。
 */
static bool split_latlon(const char *latlon, char *lat, size_t lat_cap,
                         char *lon, size_t lon_cap)
{
    const char *comma = strchr(latlon, ',');
    if (comma == NULL) {
        return false;
    }
    size_t n = (size_t)(comma - latlon);
    if (n == 0 || n >= lat_cap) {
        return false;
    }
    memcpy(lat, latlon, n);
    lat[n] = '\0';
    snprintf(lon, lon_cap, "%s", comma + 1);
    return lon[0] != '\0';
}

static weather_err_t resolve_latlon(char *out, size_t out_cap)
{
    if (s_latlon[0] != '\0') {          /* 已缓存 */
        snprintf(out, out_cap, "%s", s_latlon);
        return WEATHER_OK;
    }

    const char *loc = s_cfg.qweather_loc;
    if (loc[0] == '\0') {
        return WEATHER_ERR_NO_CONFIG;
    }

    /* 已经是 "经度,纬度" 或 "纬度,经度" —— 和风两种写法都接受，原样透传 */
    if (strchr(loc, ',') != NULL) {
        snprintf(s_latlon, sizeof(s_latlon), "%s", loc);
        snprintf(out, out_cap, "%s", s_latlon);
        return WEATHER_OK;
    }

    /* 纯数字 => 当作 LocationID，走 GeoAPI 换坐标 */
    bool digits_only = true;
    for (const char *p = loc; *p; p++) {
        if (*p < '0' || *p > '9') {
            digits_only = false;
            break;
        }
    }
    if (!digits_only) {
        /* 既不是坐标也不是纯数字（例如直接写了城市名）—— 原样试一次，
         * 让服务端去报错，比在这里静默失败更容易排查。 */
        snprintf(s_latlon, sizeof(s_latlon), "%s", loc);
        snprintf(out, out_cap, "%s", s_latlon);
        return WEATHER_OK;
    }

    char q[128];
    snprintf(q, sizeof(q), "/geo/v2/city/lookup?location=%s&lang=zh", loc);

    char *body = (char *)malloc(RESP_BUF_SIZE);
    if (body == NULL) {
        return WEATHER_ERR_PARSE;
    }
    weather_err_t rc = http_get_json(q, body, RESP_BUF_SIZE, NULL);
    if (rc == WEATHER_OK) {
        cJSON *root = cJSON_Parse(body);
        if (root != NULL) {
            /* v1: {"location":[{"lat":"22.27","lon":"113.57",...}]}
             * v7: {"location":[{"lat":"22.27","lon":"113.57",...}]} 结构相同 */
            const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "location");
            const cJSON *first = cJSON_IsArray(arr) ? cJSON_GetArrayItem(arr, 0) : NULL;
            const char *lat = jstr(first, "lat");
            const char *lon = jstr(first, "lon");
            /* ★ 顺便把服务端认定的地名记下来，供界面显示。
             *   GeoAPI 的 location[0] 里有 name / adm2 / adm1：
             *     101280703 -> name="金湾", adm2="珠海", adm1="广东省"
             *     101281601 -> name="东莞", adm2="东莞", adm1="广东省"
             *   用它比用配置里的城市名可靠 —— 配置填错时界面会自动纠正，
             *   而不是一直显示错的（历史上就出现过"显示珠海、数据是东莞"）。
             *   只取 name（区/县级），因为面板上只有约 66px 宽。 */
            const char *name = jstr(first, "name");
            if (name != NULL && name[0] != '\0') {
                snprintf(s_city_from_api, sizeof(s_city_from_api), "%s", name);
            }
            if (lat != NULL && lon != NULL) {
                snprintf(s_latlon, sizeof(s_latlon), "%s,%s", lat, lon);
                snprintf(out, out_cap, "%s", s_latlon);
                ESP_LOGI(TAG, "LocationID %s 解析为坐标 %s（地名 %s）",
                         loc, s_latlon,
                         s_city_from_api[0] ? s_city_from_api : "?");
                rc = WEATHER_OK;
            } else {
                log_body_head("GeoAPI 查坐标", body);
                rc = WEATHER_ERR_PARSE;
            }
            cJSON_Delete(root);
        } else {
            log_body_head("GeoAPI 查坐标", body);
            rc = WEATHER_ERR_PARSE;
        }
    }
    free(body);
    return rc;
}

void weather_client_init(const app_config_t *cfg){
    if (cfg == NULL) {
        return;
    }
    if (s_cfg_mux == NULL) {
        s_cfg_mux = xSemaphoreCreateMutex();
    }
    s_cfg = *cfg;
    s_configured = true;

    /* 仅在尚无 GeoAPI 解析出的城市名时预置配置城市，避免每轮 reopen 覆盖已纠正的地名。 */
    if (s_city_from_api[0] == '\0') {
        app_state_set_city(s_cfg.qweather_city);
    }

    if (s_client == NULL) {
        /* ★ esp_http_client_init() 会校验「必须提供 URL，或同时提供 host 和 path」，
         *   否则直接报 "config should have either URL or host & path" 并返回 NULL。
         *   我们的 URL 是每次请求时用 esp_http_client_set_url() 拼出来的，
         *   所以初始化时先给一个占位 URL 把校验过掉。
         *   注意这个占位串必须活得足够久（静态存储期），不能是栈上的临时数组。 */
        static char s_placeholder_url[224];
        char host[192];
        (void)host_without_scheme(s_cfg.qweather_host, host, sizeof(host));
        if (host[0] == '\0') {
            ESP_LOGE(TAG, "天气 Host 为空或非法，HTTP 客户端不创建");
            return;
        }
        snprintf(s_placeholder_url, sizeof(s_placeholder_url),
                 "https://%s/v7/weather/now", host);

        const esp_http_client_config_t http_cfg = {
            .url = s_placeholder_url,
            .method = HTTP_METHOD_GET,
            .timeout_ms = HTTP_TIMEOUT_MS,
            .event_handler = http_event_cb,
            /* ---- 证书校验：由 CONFIG_APP_WEATHER_VERIFY_CERT 决定 ----------
             *
             * 打开（y）：用内嵌的和风 CA 做**完整校验**。
             *   QWEATHER_CA_PEM 里是服务器实际发下来的
             *   [YR2 中间证书 + Root YR（由 ISRG Root X1 交叉签名）]，
             *   由 tools/fetch_qweather_ca.py 抓取生成。
             *   之所以不能用 IDF 自带的 crt_bundle：IDF 6.1 的 bundle
             *   缺 Let's Encrypt 的 ISRG Root YR，而和风已切到那条链。
             *
             * 关闭（默认 n）：不挂任何 CA，等价于参考实现里的 setInsecure()。
             *   原因见 Kconfig 里那一大段说明：在 IDF 6.1 上，做完整校验时
             *   握手会在 ECDHE-RSA-AES128-GCM-SHA256 上因 AEAD 认证失败而中断
             *   （-0x008D = MBEDTLS_ERR_SSL_INVALID_MAC，GCM tag 不匹配），
             *   而证书链、TLS 版本、AES 硬件加速三项都已逐一排除。
             *   对同一 Host/Key 的参考实现在 Arduino/IDF 5.x 上正常。
             *
             * 注意这里**不要**再去设 tls_version：钉 TLS 1.2 实测无效，
             * 留着只会让后来人误以为它有用。
             * ------------------------------------------------------------------ */
#if CONFIG_APP_WEATHER_VERIFY_CERT
            .cert_pem = QWEATHER_CA_PEM,
#else
            /* 不提供 CA 即跳过校验；仍然走 HTTPS（加密），只是不验证对端身份 */
#endif
            /* ---- 连接复用：由 CONFIG_APP_HTTP_KEEPALIVE 决定 ----------------
             * 默认关闭，与参考实现（每次 new WiFiClientSecure）一致。
             * 关掉的理由见 Kconfig：握手是在"解密服务器记录"这一步失败的
             * （-0x8D = MBEDTLS_ERR_SSL_INVALID_MAC），而我们发出的 Finished
             * 服务器是接受的 —— 加密方向正常、只有解密方向不正常，很像
             * 方向相关的记录状态/序号错位，而复用连接最易引入这种错位。 */
#if CONFIG_APP_HTTP_KEEPALIVE
            .keep_alive_enable = true,
#else
            .keep_alive_enable = false,
#endif
            .buffer_size = 2048,
            .buffer_size_tx = 1024,
            .disable_auto_redirect = true,
            /* 注意：这里**没有** disable_auto_decompress 这个选项 ——
             * ESP-IDF 6.1 的 esp_http_client 已完全不含 gzip 处理
             * （组件里搜不到 accept-encoding / Content-Encoding）。
             * gzip 由本文件的 gzip_inflate() + HTTP_EVENT_ON_HEADER 自己处理。 */
        };
        s_client = esp_http_client_init(&http_cfg);
        if (s_client == NULL) {
            ESP_LOGE(TAG, "http client 初始化失败（占位 URL: %s）", s_placeholder_url);
            return;
        }
        /* 不再手工设置 accept-encoding：IDF 6.1 的 esp_http_client 已经
         * **完全不处理 gzip**（既不自动发这个头，也不自动解压），
         * 所以由我们自己声明并自己解（见 gzip_inflate）。 */
        esp_http_client_set_header(s_client, "Accept-Encoding", "gzip");
        esp_http_client_set_header(s_client, "user-agent", "esp32-rlcd-assistant/1.0");
        if (s_cfg.qweather_key[0]) {
            esp_http_client_set_header(s_client, "X-QW-Api-Key", s_cfg.qweather_key);
        }
        /* 把实际会用的主机名打出来 —— 配错 host（带 scheme、
         * 写成控制台页面地址、或漏了 .re.）时，这一行能立刻看出来。
         * Key 只报"是否已设置"，不输出任何片段。 */
        ESP_LOGI(TAG, "HTTP 客户端就绪 (host=%s, key_set=%d, loc=%s)",
                 host, s_cfg.qweather_key[0] != '\0', s_cfg.qweather_loc);
    }
}

/** 丢弃旧客户端并重建：weather_client_init() 在 s_client == NULL 时才会新建。 */
static void weather_client_reopen(void)
{
    if (s_client != NULL) {
        esp_http_client_cleanup(s_client);
        s_client = NULL;
    }
    weather_client_init(&s_cfg);
}

int weather_client_last_http_status(void)
{
    return s_last_http_status;
}

uint32_t weather_client_last_duration_ms(void)
{
    return s_last_duration_ms;
}

const char *weather_client_last_api_code(void)
{
    return s_last_api_code[0] ? s_last_api_code : "-";
}

/* ==========================================================================
 * TLS 连通性对照诊断（仅 CONFIG_APP_TLS_PROBE 打开时编入）
 *
 * 目的：判定"与和风握手失败"是**和风这条链路特有**，还是**本设备 TLS 普遍问题**。
 * 做法：在正式刷新之前，依次对若干已知可用的 HTTPS 站点各建一次连接，
 *       把结果打出来。这样同一轮烧录就能得到对照结论，不用反复改代码。
 *
 * 这是诊断代码，不参与业务逻辑：探测失败不影响天气刷新（反正也刷不出来）。
 * 结论拿到后把 CONFIG_APP_TLS_PROBE 关掉即可，代码留着以备后用。
 * ========================================================================== */
#ifdef CONFIG_APP_TLS_PROBE
static const char *const PROBE_HOSTS[] = {
    "https://www.baidu.com/",                 /* 国内，RSA/国密混合，最常用的对照 */
    "https://api.github.com/",                /* 国外，Let's Encrypt / DigiCert */
    "https://ntp.aliyun.com/",                /* 国内，与 SNTP 同源 */
    "https://n92k5qhnmh.re.qweatherapi.com/geo/v2/city/lookup?location=101281601&lang=zh",
};

static void tls_probe_run(void)
{
    ESP_LOGW(TAG, "=== TLS 对照诊断开始（%d 个站点）===",
             (int)(sizeof(PROBE_HOSTS) / sizeof(PROBE_HOSTS[0])));

    /* ★ 先打内存。这一轮排查的转折点就在这里：
     *   真正的失败原因是 mbedTLS 动态缓冲申请不到内存
     *       E Dynamic Impl: alloc(5112 bytes) failed
     *       E esp-tls-mbedtls: mbedtls_ssl_handshake returned -0x008D
     *   那个 -0x8D 是分配失败的**次生错误**，不是 AD 认证失败。
     *   所以每次建连前后都把堆信息打出来，一眼就能看出是不是内存问题。 */
    ESP_LOGW(TAG, "堆: 内部空闲 %u B / 最小 %u B，PSRAM 空闲 %u B，最大可分配块 %u B",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));

    for (size_t i = 0; i < sizeof(PROBE_HOSTS) / sizeof(PROBE_HOSTS[0]); i++) {
        const char *url = PROBE_HOSTS[i];

        const size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        const size_t before_big = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);

        esp_http_client_config_t cfg = {
            .url = url,
            .method = HTTP_METHOD_GET,
            .timeout_ms = 10000,
            /* ★ 必须给一个校验方式，否则 esp_tls 会在 setup 阶段就拒绝：
             *     "No server verification option set in esp_tls_cfg_t structure"
             *     -> ESP_ERR_MBEDTLS_SSL_SETUP_FAILED (0x8017)
             *   这样 TLS 根本不会开始握手，测出来的不是我们想看的东西。
             *   （我第一版探针就踩了这个坑，把 setup 失败误读成了握手失败。）
             *
             *   这里用 IDF 自带的证书包：对百度/GitHub 这类站点它够用，
             *   而和风因为证书链较新（缺 ISRG Root YR）可能仍会失败 ——
             *   那正好也能看出来"证书链问题"与"握手本身问题"的区别。 */
            .crt_bundle_attach = esp_crt_bundle_attach,
            .keep_alive_enable = false,
            .buffer_size = 1024,
            .buffer_size_tx = 512,
            .disable_auto_redirect = true,
            .tls_version = ESP_HTTP_CLIENT_TLS_VER_ANY,
        };

        esp_http_client_handle_t c = esp_http_client_init(&cfg);
        if (c == NULL) {
            ESP_LOGE(TAG, "[%d] 客户端初始化失败: %s", (int)i, url);
            continue;
        }
        /* 只取响应头，不下载 body */
        esp_http_client_set_header(c, "Accept-Encoding", "identity");

        const esp_err_t err = esp_http_client_perform(c);
        if (err == ESP_OK) {
            ESP_LOGW(TAG, "[%d] OK   HTTP %d  %s", (int)i,
                     esp_http_client_get_status_code(c), url);
        } else {
            const int e = esp_http_client_get_errno(c);
            ESP_LOGE(TAG, "[%d] FAIL %s (errno=%d)  %s", (int)i,
                     esp_err_to_name(err), e, url);
        }
        ESP_LOGW(TAG, "[%d] 堆: 前 %u B(最大块 %u) -> 后 %u B(最大块 %u)",
                 (int)i, (unsigned)before, (unsigned)before_big,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        esp_http_client_cleanup(c);
    }
    ESP_LOGW(TAG, "=== TLS 对照诊断结束 ===");
}
#endif /* CONFIG_APP_TLS_PROBE */

/**
 * @brief 把 esp_http_client 的错误码翻成一句能指导排查的话。
 *
 * 之前这里对所有失败都打"TLS 握手失败"，但实际最常见的
 * ESP_ERR_HTTP_FETCH_HEADER 是"读响应头失败"——可能是连接被复用坏了，
 * 也可能是 TLS 记录层读失败。一句话说错，排查方向就全错了。
 */
static const char *http_err_text(esp_err_t err)
{
    switch (err) {
    case ESP_ERR_HTTP_CONNECT:           return "TCP 连接失败（DNS/端口不通）";
    case ESP_ERR_HTTP_CONNECTION_CLOSED: return "对端关闭了连接";
    case ESP_ERR_HTTP_FETCH_HEADER:      return "读响应头失败（连接复用失效或 TLS 读失败）";
    case ESP_ERR_HTTP_WRITE_DATA:        return "发送请求失败";
    case ESP_ERR_HTTP_MAX_REDIRECT:      return "重定向次数过多";
    case ESP_ERR_HTTP_INVALID_TRANSPORT: return "传输层无效";
    default:
        if (err == (ESP_ERR_ESP_TLS_BASE + 0x04)) {
            return "证书校验失败（多半是系统时间不对）";
        }
        return "见上面 esp-tls 日志";
    }
}

/** 应用挂起配置（定义在文件末尾，weather_client_refresh() 开头会调用） */
static void weather_apply_pending(void);

/**
 * @brief 把 weather_err_t 翻成一句人话（网页的"失败原因"直接用）。
 *
 * 注意 WEATHER_ERR_HTTP 同时覆盖"连不上/TLS 之外的传输错误"和"HTTP 非 200"，
 * 所以文案写得宽一点，具体状态码看串口日志里的 `HTTP %d`。
 */
static const char *weather_err_text(weather_err_t rc)
{
    switch (rc) {
    case WEATHER_OK:            return "";
    case WEATHER_ERR_NO_CONFIG: return "未配置 API Host / Key";
    case WEATHER_ERR_NO_NET:    return "网络未连接";
    case WEATHER_ERR_HTTP:      return "HTTP 请求失败（超时/非 200/DNS）";
    case WEATHER_ERR_TLS:       return "TLS 握手失败（多为内部 RAM 不足）";
    case WEATHER_ERR_PARSE:     return "响应解析失败（结构变了？）";
    case WEATHER_ERR_API:       return "接口返回错误码（Key/额度/位置）";
    default:                    return "未知错误";
    }
}

weather_err_t weather_client_refresh(void)
{
    const int64_t t_start = esp_timer_get_time();

    /* ★ 先把网页改过的新配置应用上，再做任何判断。
     *
     * 这一句原来放在下面两个早退检查之后，结果是：
     *   · 上次保存时 Key 被存成空串 → 本轮在"未配置 Key"处直接返回，
     *     新填的 Key 永远轮不到应用 → 界面永远"不通"，只有重启才好；
     *   · 同理，任何导致早退的旧状态都会把新配置挡住。
     * 早退检查必须看到的是"最新配置"，所以应用必须放在最前面。 */
    weather_apply_pending();

    /* ★ 每轮都重建客户端（见函数头的说明）：esp_http_client 的状态机在失败后
     *   会停在 HTTP_STATE_REQ_COMPLETE_DATA，下一次 perform 于是跳过 connect，
     *   直接去读响应头 → 十几毫秒就报 FETCH_HEADER，而且永远好不了。 */
    weather_client_reopen();

    s_last_http_status = 0;         /* 每轮重新记录，避免沿用上一轮的状态码 */

    if (!s_configured || s_client == NULL) {
        /* ★ 以前这里直接 return，app_state 一动不动 —— 界面就永远停在
         *   "等待天气数据"，连"同步失败"都不会显示，等于把故障藏起来了。 */
        ESP_LOGE(TAG, "HTTP 客户端未就绪（s_client=%p），跳过本轮刷新", (void *)s_client);
        app_state_weather_fail(WEATHER_ERR_NO_CONFIG);
        return WEATHER_ERR_NO_CONFIG;
    }
    if (s_cfg.qweather_key[0] == '\0') {
        ESP_LOGW(TAG, "未配置和风 API Key，跳过");
        app_state_weather_fail(WEATHER_ERR_NO_CONFIG);
        return WEATHER_ERR_NO_CONFIG;
    }

#ifdef CONFIG_APP_TLS_PROBE
    /* 只跑一次，避免每 30 分钟刷一次诊断 */
    static bool s_probe_done = false;
    if (!s_probe_done) {
        s_probe_done = true;
        tls_probe_run();
    }
#endif

    /* 打一次内部 RAM：TLS 握手失败最常见的原因就是内部 RAM 不够
       （见 README §15.2），排查时最需要的就是这三个数。 */
    ESP_LOGI(TAG, "内存：内部空闲 %u B / 最大块 %u B / PSRAM 空闲 %u B",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    app_state_weather_begin();

    /* 缓冲区放在堆上（8KB），避免占用网络任务的栈 */
    char *body = (char *)malloc(RESP_BUF_SIZE);
    if (body == NULL) {
        app_state_weather_fail(WEATHER_ERR_PARSE);
        return WEATHER_ERR_PARSE;
    }

    app_weather_t w;
    memset(&w, 0, sizeof(w));

    weather_err_t rc;
    size_t n = 0;
    char q[160];
    char latlon[32] = {0};

    /* --- 0. 先把"位置"解析成经纬度 --------------------------------------
     * v1 的三个接口路径参数都是 {lat}/{lon}，而用户配置更可能是
     * LocationID（如 101281601）。所以在请求前先确定坐标：
     *   · 配置里已经是 "lat,lon"            → 直接用
     *   · 配置里是纯数字 LocationID          → 调 GeoAPI /geo/v2/city/lookup 换
     *                                      （结果缓存在 s_latlon，只需换一次）
     * -------------------------------------------------------------------- */
    rc = resolve_latlon(latlon, sizeof(latlon));
    if (rc != WEATHER_OK) {
        ESP_LOGW(TAG, "无法确定经纬度（location=%s）", s_cfg.qweather_loc);
        goto done;
    }
    /* resolve_latlon 之后再写 w.city，确保首次刷新就能立刻拿到 GeoAPI 纠正后的城市名 */
    snprintf(w.city, sizeof(w.city), "%s",
             s_city_from_api[0] ? s_city_from_api : s_cfg.qweather_city);
    ESP_LOGI(TAG, "使用坐标 %s", latlon);

    /* v1 的经纬度是两段路径参数，先拆开 */
    char lat[20] = {0};
    char lon[20] = {0};
    if (!split_latlon(latlon, lat, sizeof(lat), lon, sizeof(lon))) {
        ESP_LOGW(TAG, "坐标格式不对（应为 lat,lon）：%s", latlon);
        rc = WEATHER_ERR_PARSE;
        goto done;
    }

    /* --- 1. 实时天气（v1）----------------------------------------------- */
    snprintf(q, sizeof(q), "/weather/v1/current/%s/%s?lang=zh", lat, lon);
    rc = http_get_json(q, body, RESP_BUF_SIZE, &n);
    if (rc == WEATHER_OK) {
        rc = parse_now(body, &w);
    }
    if (rc != WEATHER_OK) {
        ESP_LOGW(TAG, "实时天气失败 (%d)", (int)rc);
        goto done;
    }

    /* --- 2. 三日预报（v1）----------------------------------------------- */
    snprintf(q, sizeof(q), "/weather/v1/daily/%s/%s?days=%d&lang=zh",
             lat, lon, (int)WEATHER_DAYS_MAX);
    rc = http_get_json(q, body, RESP_BUF_SIZE, &n);
    if (rc == WEATHER_OK) {
        rc = parse_daily3(body, &w);
    }
    if (rc != WEATHER_OK) {
        ESP_LOGW(TAG, "每日预报失败 (%d)", (int)rc);
        goto done;
    }

    /* --- 3. 天气预警（v1；失败不致命，最多是没有预警） ------------------ */
    snprintf(q, sizeof(q), "/weatheralert/v1/current/%s/%s?lang=zh", lat, lon);
    if (http_get_json(q, body, RESP_BUF_SIZE, &n) == WEATHER_OK) {
        (void)parse_warning(body, &w);
    } else {
        ESP_LOGD(TAG, "预警接口不可用，按无预警处理");
    }

    rc = WEATHER_OK;

done:
    free(body);
    s_last_duration_ms = (uint32_t)((esp_timer_get_time() - t_start) / 1000);

    if (rc == WEATHER_OK) {
        app_state_weather_commit(&w);
        app_state_svc(APP_SVC_WEATHER, true, s_last_duration_ms, 0, NULL);
        ESP_LOGI(TAG, "天气刷新完成，耗时 %u ms", (unsigned)s_last_duration_ms);
        char detail[40];
        (void)snprintf(detail, sizeof(detail), "刷新成功  %ums", (unsigned)s_last_duration_ms);
        boot_trace_log("和风天气", detail);
    } else {
        app_state_weather_fail((int)rc);
        char reason[APP_SVC_REASON_LEN];
        if (rc == WEATHER_ERR_HTTP && s_last_http_status > 0) {
            /* 有状态码就说得具体点：401 和"超时"对用户是完全不同的下一步 */
            const char *hint = "接口返回错误";
            switch (s_last_http_status) {
            case 400: hint = "请求参数不对（位置/路径）"; break;
            case 401:
            case 403: hint = "Key 无效、无权限或额度用尽"; break;
            case 404: hint = "Host 或接口路径不对"; break;
            case 429: hint = "调用超量（免费额度）"; break;
            default:
                if (s_last_http_status >= 500) {
                    hint = "和风服务器错误";
                }
                break;
            }
            snprintf(reason, sizeof(reason), "HTTP %d（%s）", s_last_http_status, hint);
        } else {
            snprintf(reason, sizeof(reason), "%s", weather_err_text(rc));
        }
        app_state_svc(APP_SVC_WEATHER, false, 0, (int)rc, reason);
        ESP_LOGW(TAG, "天气刷新失败 rc=%d，耗时 %u ms，保留上次数据",
                 (int)rc, (unsigned)s_last_duration_ms);
    }
    return rc;
}

esp_err_t weather_client_apply_config(const app_config_t *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    /* ★ 这里**不能**直接改 s_cfg / s_client：
     *   调用方是 httpd 任务，而 net_task 可能正拿同一个 s_client 在发请求，
     *   并发调用 esp_http_client_set_header() 会把句柄搞坏。
     *   所以只登记一份挂起配置，等 refresh() 自己在开头应用（那时是单线程）。 */
    if (s_cfg_mux == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_cfg_mux, pdMS_TO_TICKS(100)) != pdTRUE) {
        ESP_LOGW(TAG, "配置锁忙，本次网页配置未登记");
        return ESP_ERR_TIMEOUT;
    }
    s_pending_cfg = *cfg;
    s_cfg_dirty = true;
    xSemaphoreGive(s_cfg_mux);

    ESP_LOGI(TAG, "天气配置已登记: host=%s loc=%s 间隔=%u 分钟（下一轮刷新生效）",
             cfg->qweather_host, cfg->qweather_loc,
             (unsigned)cfg->weather_interval_min);
    return ESP_OK;
}

/** 把挂起的配置真正应用到 s_cfg / s_client（只在 refresh 开头调用）。 */
static void weather_apply_pending(void)
{
    if (s_cfg_mux == NULL ||
        xSemaphoreTake(s_cfg_mux, pdMS_TO_TICKS(100)) != pdTRUE) {
        return;
    }
    if (!s_cfg_dirty) {
        xSemaphoreGive(s_cfg_mux);
        return;
    }
    app_config_t pending = s_pending_cfg;
    s_cfg_dirty = false;
    xSemaphoreGive(s_cfg_mux);

    /* 整结构体拷贝，而不是逐个字段 strlcpy：
       慢后加字段时最容易犯的错就是"这里忘了同步"，而且症状是"改了配置不生效"，
       极难查。s_cfg 与 s_pending_cfg 同类型，直接赋值最省心。 */
    s_cfg = pending;

    /* 换城市后旧经纬度/旧地名必须作废，否则会继续用旧坐标 */
    s_latlon[0] = '\0';
    s_city_from_api[0] = '\0';

    if (s_client != NULL) {
        esp_http_client_set_header(s_client, "X-QW-Api-Key", s_cfg.qweather_key);
    }
    /* 不打 Key 的任何片段：只需说明"有没有设置"。 */
    ESP_LOGI(TAG, "天气配置已生效: host=%s loc=%s key_set=%d",
             s_cfg.qweather_host, s_cfg.qweather_loc, s_cfg.qweather_key[0] != '\0');
}

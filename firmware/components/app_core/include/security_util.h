/**
 * @file security_util.h
 * @brief 管理面用到的纯函数：Host 校验、秘密字段语义、令牌比较、Origin 判断。
 *
 * 放在头文件里是有意为之：不依赖 ESP-IDF / cJSON / 堆，
 * 方便在电脑上用普通 C 编译器做边界测试（见 tools/check_security_config.py）。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * QWeather Host 校验
 *
 * 允许：
 *   host.example.com
 *   https://host.example.com
 * 拒绝：
 *   http://...（非 HTTPS）
 *   任何 userinfo（user@host）、路径 / 查询 / 片段、端口、空白/控制字符
 * ========================================================================== */
static inline bool sec_is_alnum(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

static inline bool sec_host_is_valid(const char *host)
{
    if (host == NULL) {
        return false;
    }
    const char *p = host;
    if (strncasecmp(p, "https://", 8) == 0) {
        p += 8;
    } else if (strchr(p, ':') != NULL) {
        /* "http://"、其它 scheme、带端口的 host 一律拒绝 */
        return false;
    }

    const size_t len = strlen(p);
    if (len == 0 || len > 253) {
        return false;
    }

    size_t label = 0;
    char prev = '\0';
    for (size_t i = 0; i < len; i++) {
        const char c = p[i];
        if (c == '.') {
            if (label == 0 || label > 63 || prev == '-') {
                return false;
            }
            label = 0;
            prev = c;
            continue;
        }
        if (!sec_is_alnum(c) && c != '-') {
            return false;
        }
        if (c == '-' && label == 0) {
            return false;
        }
        if (++label > 63) {
            return false;
        }
        prev = c;
    }
    return label > 0 && prev != '-';       /* 不能以 '.' 或 '-' 结尾 */
}

/** LocationID 或“纬度,经度”；拒绝空白和 URL 路径/查询分隔符。 */
static inline bool sec_location_is_valid(const char *location)
{
    if (location == NULL || location[0] == '\0') {
        return false;
    }
    bool comma = false;
    bool digit = false;
    bool dot = false;
    for (size_t i = 0; location[i] != '\0'; i++) {
        const char c = location[i];
        if (c >= '0' && c <= '9') {
            digit = true;
            continue;
        }
        if (c == ',' && !comma && digit && location[i + 1] != '\0') {
            comma = true;
            digit = false;
            dot = false;
            continue;
        }
        if ((c == '-' || c == '+') && (i == 0 || location[i - 1] == ',')) {
            continue;
        }
        if (c == '.' && !dot && digit && location[i + 1] >= '0' && location[i + 1] <= '9') {
            dot = true;
            continue;
        }
        return false;
    }
    return digit;
}

/* ==========================================================================
 * gzip 明文容量约定
 *
 * dst_cap 包含结尾 '\0' 的位置：produced == dst_cap 也必须失败，
 * 否则调用方写 dst[produced] 会越界一字节。
 * ========================================================================== */
static inline bool sec_plain_fits(size_t produced, size_t dst_cap)
{
    return produced > 0 && produced < dst_cap;
}

/* ==========================================================================
 * 秘密字段（API Key / MQTT 密码）的 POST 语义
 *
 *   · 字段缺失        -> KEEP（保持旧秘密）
 *   · JSON null       -> CLEAR（显式清除）
 *   · 空串 / 含 "****" -> KEEP（网页留空或掩码占位）
 *   · 其它字符串      -> SET（超过目标数组容量则 INVALID，拒绝而不是截断）
 * ========================================================================== */
typedef enum {
    SEC_SECRET_KEEP = 0,
    SEC_SECRET_CLEAR,
    SEC_SECRET_SET,
    SEC_SECRET_INVALID,
} sec_secret_action_t;

static inline sec_secret_action_t sec_secret_action(const char *value, bool present,
                                                    bool is_null, size_t dst_cap)
{
    if (!present) {
        return SEC_SECRET_KEEP;
    }
    if (is_null) {
        return SEC_SECRET_CLEAR;
    }
    if (value == NULL) {
        return SEC_SECRET_INVALID;      /* 不是字符串 */
    }
    const size_t n = strlen(value);
    if (n == 0) {
        return SEC_SECRET_KEEP;
    }
    /* 老版本 GET 返回过 "abcd****wxyz（32 位）" 这种掩码；第三方客户端
     * 如果把掩码原样回传，不能把它当成新秘密写进去。 */
    if (strstr(value, "****") != NULL) {
        return SEC_SECRET_KEEP;
    }
    if (n >= dst_cap) {
        return SEC_SECRET_INVALID;
    }
    return SEC_SECRET_SET;
}

/* ==========================================================================
 * 常数时间字符串比较（令牌）
 * ========================================================================== */
static inline bool sec_token_equal(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return false;
    }
    const size_t la = strlen(a);
    const size_t lb = strlen(b);
    if (la == 0 || lb == 0) {
        return false;
    }
    volatile unsigned diff = (unsigned)(la ^ lb);
    const size_t n = (la > lb) ? la : lb;
    for (size_t i = 0; i < n; i++) {
        const unsigned char ca = (i < la) ? (unsigned char)a[i] : 0;
        const unsigned char cb = (i < lb) ? (unsigned char)b[i] : 0;
        diff |= (unsigned)(ca ^ cb);
    }
    return diff == 0;
}

/* ==========================================================================
 * 跨站请求判断
 * ========================================================================== */

/** Sec-Fetch-Site 缺失（curl/老浏览器）或 same-origin/none 才允许。 */
static inline bool sec_fetch_site_ok(const char *site)
{
    if (site == NULL || site[0] == '\0') {
        return true;
    }
    return strcmp(site, "same-origin") == 0 || strcmp(site, "none") == 0;
}

static inline void sec_strip_port(char *s, int port)
{
    char suffix[8];
    snprintf(suffix, sizeof(suffix), ":%d", port);
    const size_t n = strlen(s);
    const size_t m = strlen(suffix);
    if (n > m && strcmp(s + n - m, suffix) == 0) {
        s[n - m] = '\0';
    }
}

/**
 * @brief Origin 是否与请求的 Host 同源。
 *
 * 只比较 scheme/host/port；Origin 里出现路径、userinfo、查询串直接判失败。
 * Host 头可能带 :80 / :443，按 scheme 的默认端口归一化后再比较。
 */
static inline bool sec_origin_matches_host(const char *origin, const char *req_host)
{
    if (origin == NULL || req_host == NULL) {
        return false;
    }

    const char *p = origin;
    int default_port = 80;
    if (strncasecmp(p, "http://", 7) == 0) {
        p += 7;
    } else if (strncasecmp(p, "https://", 8) == 0) {
        p += 8;
        default_port = 443;
    } else {
        return false;
    }
    if (p[0] == '\0' || strpbrk(p, "/?#@") != NULL) {
        return false;
    }

    char oh[160];
    char hh[160];
    if (strlen(p) >= sizeof(oh) || strlen(req_host) >= sizeof(hh)) {
        return false;
    }
    strcpy(oh, p);
    strcpy(hh, req_host);
    sec_strip_port(oh, default_port);
    sec_strip_port(hh, 80);
    if (default_port == 443) {
        sec_strip_port(hh, 443);
    }
    return strcasecmp(oh, hh) == 0;
}

#ifdef __cplusplus
}
#endif

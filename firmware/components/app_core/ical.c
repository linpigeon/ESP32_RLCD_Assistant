/**
 * @file ical.c
 * @brief 设备端 .ics 解析器（RRULE 子集展开）—— 实现见 ical.h 的说明。
 *
 * 结构：
 *   1. 日历算术（公历 ↔ 距 1970-01-01 的天数，Howard Hinnant 算法）；
 *   2. 日期时间解析（DATE / 本地 DATETIME / UTC DATETIME）；
 *   3. 行读取（CRLF、折行续行、超长截断）；
 *   4. VEVENT 状态机（BEGIN/END + 8 个属性）；
 *   5. RRULE 解析与展开（DAILY / WEEKLY / MONTHLY）；
 *   6. 结果写入调用方数组（排序 + 去重 + 容量截断）。
 *
 * ⚠ 时区：UTC（结尾 Z）用"当前时区偏移"换成本地墙钟：
 *      off = now - mktime(gmtime(now));  local = utc + off
 *   （符号说明：CST-8 下 mktime(gmtime(now)) - now = -8 小时，直接加会把时间
 *    往西推一天；所以取反，得到 +8 小时的东八区偏移。）
 *   这是设备 TZ=CST-8 且没有夏令时的前提下的正确做法；**不处理夏令时**，
 *   也不解析 TZID= 里的具体时区（一律当本地时间）。
 *
 * ⚠ 内存：本文件不做任何动态分配；状态放 .bss；栈缓冲最大 448 字节。
 *   （需求约束是"栈缓冲 <= 1KB、不得堆分配"，这里两个都满足。）
 */

#include "ical.h"

#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_log.h"

static const char *TAG = "ical";

/* ==========================================================================
 * 常量
 * ========================================================================== */

#define ICS_LINE_MAX        448         /* 逻辑行缓冲：折行拼接后的属性行 */
#define ICS_CHUNK_MAX       128         /* 单个物理行缓冲（fgets 一次读这么多） */
#define ICS_MAX_ITER        20000       /* 单个 VEVENT 的展开迭代硬上限 */
#define ICS_MAX_EXDATE      16          /* 单个 VEVENT 最多认多少条 EXDATE */
#define ICS_MAX_BYTES       (4 * 1024 * 1024)
#define ICS_DEFAULT_MIN     60          /* 既无 DTEND 也无 DURATION 时的默认时长 */
#define ICS_MIN_YEAR        2024        /* 系统时间早于这一年视为"未同步" */

#define ICS_MAX_DAYS        200000      /* 日期窗口的安全上界（约 500 年） */

/* 属性缓冲：比目标字段大一些，留出反转义/UTF-8 截断的余量 */
#define ICS_SUMMARY_MAX     72
#define ICS_LOCATION_MAX    40
#define ICS_RRULE_MAX       160
#define ICS_EXDATE_MAX      320         /* 足够容纳 16 条 17B UTC EXDATE */
#define ICS_UID_MAX         40

#define ICS_FREQ_DAILY      1
#define ICS_FREQ_WEEKLY     2
#define ICS_FREQ_MONTHLY    3

/* ==========================================================================
 * 1. 日历算术
 * ========================================================================== */

static bool is_leap_year(int y)
{
    return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

static int days_in_month(int y, int m)
{
    static const uint8_t dm[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };

    if (m < 1 || m > 12) {
        return 0;
    }
    if (m == 2 && is_leap_year(y)) {
        return 29;
    }
    return (int)dm[m - 1];
}

/** @brief 公历日期 → 距 1970-01-01 的天数（Howard Hinnant，可跨月/跨年比较）。 */
static int32_t days_from_civil(int y, int m, int d)
{
    y -= (m <= 2) ? 1 : 0;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (unsigned)((153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1);
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int32_t)era * 146097 + (int32_t)doe - 719468;
}

/** @brief 距 1970-01-01 的天数 → 公历日期（days_from_civil 的逆运算）。 */
static void civil_from_days(int32_t z, int *out_y, int *out_m, int *out_d)
{
    z += 719468;
    const int32_t era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = (unsigned)(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int y = (int)yoe + (int)era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = (mp < 10) ? (mp + 3) : (mp - 9);

    *out_y = y + (m <= 2 ? 1 : 0);
    *out_m = (int)m;
    *out_d = (int)d;
}

/** @brief 周一=0 … 周日=6（1970-01-01 是周四）。 */
static int monday_index(int32_t day)
{
    int v = (int)((day + 3) % 7);
    if (v < 0) {
        v += 7;
    }
    return v;
}

/* ==========================================================================
 * 2. 日期时间
 * ========================================================================== */

/** 解析后的日期时间（本地墙钟）。 */
typedef struct {
    int  y, m, d, hh, mm, ss;
    bool has_time;          /* false = VALUE=DATE（全天） */
    bool valid;
} ics_dt_t;

/** @brief 读 n 位十进制数字（调用方保证 src 至少可读 n 字节）。 */
static bool digits_n(const char *s, size_t n, int *out)
{
    int v = 0;
    if (n == 0) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
        const int digit = s[i] - '0';
        if (v > (INT_MAX - digit) / 10) {
            return false;
        }
        v = v * 10 + digit;
    }
    *out = v;
    return true;
}

/**
 * @brief UTC 墙钟 → 本地墙钟（不处理夏令时）。
 *
 * 求当前时区偏移（CST-8 时是 +8 小时）：
 *     off = now - mktime(gmtime(now))
 * gmtime(now) 给出 UTC 分量，mktime 把它当本地时间解释，差值正好是
 * "本地比 UTC 快多少"（带符号）。然后 local = utc + off。
 * 设备 TZ 固定 CST-8、没有夏令时，所以这个偏移全年恒定。
 */
static void dt_utc_to_local(ics_dt_t *dt)
{
    const time_t now = time(NULL);
    struct tm g;
    if (now <= 0 || gmtime_r(&now, &g) == NULL) {
        return;                         /* 时间不可用：保守地原样保留 */
    }
    const time_t as_local = mktime(&g); /* mktime 会就地规范化 g，之后不再用 */
    if (as_local == (time_t)-1) {
        return;
    }
    const int64_t off = (int64_t)now - (int64_t)as_local;
    const int64_t sec = (int64_t)days_from_civil(dt->y, dt->m, dt->d) * 86400 +
                        (int64_t)dt->hh * 3600 + (int64_t)dt->mm * 60 + dt->ss + off;
    int64_t days = sec / 86400;
    int rem = (int)(sec % 86400);
    if (rem < 0) {
        rem += 86400;
        days--;
    }
    int y = 0;
    int m = 0;
    int d = 0;
    civil_from_days((int32_t)days, &y, &m, &d);
    dt->y = y;
    dt->m = m;
    dt->d = d;
    dt->hh = rem / 3600;
    dt->mm = (rem / 60) % 60;
    dt->ss = rem % 60;
}

/**
 * @brief 解析 iCalendar 的 DATE / DATE-TIME 值。
 *
 * 支持：YYYYMMDD、YYYYMMDDTHHMMSS、YYYYMMDDTHHMMSSZ（Z 结尾按 UTC 换算）。
 * @param force_date 属性带 VALUE=DATE 时为 true（强制全天）。
 */
static bool dt_parse(const char *s, size_t n, bool force_date, ics_dt_t *out)
{
    memset(out, 0, sizeof(*out));
    out->valid = false;

    while (n > 0 && (*s == ' ' || *s == '\t')) {
        s++;
        n--;
    }
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t')) {
        n--;
    }

    bool utc = false;
    if (n > 0 && (s[n - 1] == 'Z' || s[n - 1] == 'z')) {
        utc = true;
        n--;
    }

    bool date_only = false;
    if (n == 8) {
        date_only = true;
    } else if (n == 15 && (s[8] == 'T' || s[8] == 't')) {
        date_only = false;
    } else {
        return false;
    }

    int y = 0;
    int m = 0;
    int d = 0;
    if (!digits_n(s, 4, &y) || !digits_n(s + 4, 2, &m) || !digits_n(s + 6, 2, &d)) {
        return false;
    }
    int hh = 0;
    int mm = 0;
    int ss = 0;
    if (!date_only) {
        if (!digits_n(s + 9, 2, &hh) || !digits_n(s + 11, 2, &mm) ||
            !digits_n(s + 13, 2, &ss)) {
            return false;
        }
    }

    if (y < 1970 || y > 2099 || m < 1 || m > 12) {
        return false;
    }
    if (d < 1 || d > days_in_month(y, m)) {
        return false;
    }
    if (hh > 23 || mm > 59 || ss > 60) {     /* 允许 60 秒闰秒，输出时不用秒 */
        return false;
    }

    out->y = y;
    out->m = m;
    out->d = d;
    out->hh = hh;
    out->mm = mm;
    out->ss = ss;
    out->has_time = !(date_only || force_date);

    if (utc && out->has_time) {
        dt_utc_to_local(out);
        if (out->y < 1970 || out->y > 2099) {
            return false;
        }
    }
    out->valid = true;
    return true;
}

/* ==========================================================================
 * 3. 行读取（CRLF / 折行 / 超长截断）
 * ========================================================================== */

static void append_bytes(char *out, size_t cap, size_t *len,
                         const char *src, size_t from, size_t to)
{
    for (size_t i = from; i < to && *len + 1 < cap; i++) {
        out[*len] = src[i];
        (*len)++;
    }
    out[*len] = '\0';
}

/**
 * @brief 读一条**逻辑行**：自动拼接 RFC 5545 的折行（空格/TAB 开头的续行）。
 *
 * 实现细节：整行读完后还要"偷看"下一行是不是续行；不是就用 fseek 退回去
 * （文件以 "rb" 打开，可以按字节回退）。这样只需要一个 128 字节的物理行
 * 缓冲，不必把上一行再存一份。
 *
 * 超长逻辑行按 cap 截断（需求允许），截断后剩余部分继续读掉但丢弃。
 *
 * @return true 读到了一条非空逻辑行；false = 文件结束或没有任何内容。
 */
static bool read_logical_line(FILE *f, char *out, size_t cap)
{
    char chunk[ICS_CHUNK_MAX];
    size_t len = 0;
    bool got = false;
    bool long_line = false;     /* 上一条 fgets 没读到 '\n'：本物理行还没结束 */

    if (cap == 0) {
        return false;
    }
    out[0] = '\0';

    for (;;) {
        if (fgets(chunk, sizeof(chunk), f) == NULL) {
            break;
        }
        const size_t clen = strlen(chunk);
        if (clen == 0) {
            break;
        }
        const bool complete = (chunk[clen - 1] == '\n');
        const bool cont = long_line || chunk[0] == ' ' || chunk[0] == '\t';

        if (got && !cont) {
            /* 下一条属性：把这一行退回给下一次调用 */
            if (fseek(f, -(long)clen, SEEK_CUR) != 0) {
                ESP_LOGW(TAG, "fseek 回退失败，丢弃一行");
            }
            break;
        }

        size_t start = 0;
        if (cont && !long_line) {
            /* RFC 5545：折行时插入的是"CRLF + 一个空白"，展开只去掉这一个字符。
             * 多去掉会把内容里本来就有的空格吃掉（英文标题在折行处正好有空格时）。 */
            if (start < clen && (chunk[start] == ' ' || chunk[start] == '\t')) {
                start++;
            }
        }
        size_t end = clen;
        while (end > start && (chunk[end - 1] == '\n' || chunk[end - 1] == '\r')) {
            end--;
        }

        append_bytes(out, cap, &len, chunk, start, end);
        got = true;
        long_line = !complete;
    }
    return got;
}

/* ==========================================================================
 * 4. VEVENT 状态（放 .bss：解析器只由 HTTP 任务同步调用，不需要重入）
 * ========================================================================== */

/** 一条 EXDATE（已解析成本地日期 + 可选时间）。 */
typedef struct {
    int32_t day;
    int     minutes;
    bool    has_time;
} ics_ex_t;

typedef struct {
    bool     active;
    bool     has_dtstart;
    bool     has_dtend;
    bool     has_duration;
    bool     all_day;
    bool     bad_value;         /* DTSTART/DTEND/DURATION 解析失败 */
    bool     has_rrule;
    int      sub_depth;         /* VEVENT 内嵌子组件深度（如 VALARM），>0 时忽略属性 */
    ics_dt_t dtstart;
    ics_dt_t dtend;
    int      duration_min;
    char     summary[ICS_SUMMARY_MAX];
    char     location[ICS_LOCATION_MAX];
    char     rrule[ICS_RRULE_MAX];
    char     exdate[ICS_EXDATE_MAX];
    char     uid[ICS_UID_MAX];
} ics_ev_t;

static ics_ev_t s_ev;
static ics_ex_t s_ex[ICS_MAX_EXDATE];
static int      s_ex_count;

/** @brief 展开上下文：结果数组 + 统计 + 窗口（按"距 1970 的天数"表示）。 */
typedef struct {
    sched_event_t *out;
    size_t         cap;
    size_t         n;
    ical_stats_t  *st;
    int32_t        win_start;
    int32_t        win_end;     /* 不含 */
} ics_ctx_t;

/* ==========================================================================
 * 小工具：大小写不敏感比较 / 反转义 / UTF-8 安全截断 / 格式化
 * ========================================================================== */

static char ascii_lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

/** @brief 大小写不敏感比较 s[0..n) 与字面量 lit（长度必须相等）。 */
static bool name_eq(const char *s, size_t n, const char *lit)
{
    const size_t l = strlen(lit);
    if (n != l) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if (ascii_lower(s[i]) != ascii_lower(lit[i])) {
            return false;
        }
    }
    return true;
}

/** @brief 参数串里是否有 KEY=VALUE（大小写不敏感，值必须完全相等）。 */
static bool param_match(const char *params, size_t len, const char *key, const char *want)
{
    size_t i = 0;
    while (i < len) {
        size_t start = i;
        while (i < len && params[i] != ';') {
            i++;
        }
        const size_t end = i;
        if (start < end) {
            size_t eq = start;
            while (eq < end && params[eq] != '=') {
                eq++;
            }
            if (eq < end && name_eq(params + start, eq - start, key) &&
                name_eq(params + eq + 1, end - eq - 1, want)) {
                return true;
            }
        }
        if (i < len && params[i] == ';') {
            i++;
        }
    }
    return false;
}

/**
 * @brief iCalendar 文本反转义：\, → ',' ；\; → ';' ；\n / \N → 空格；\\ → '\'。
 *        就地处理（输出永远不长于输入），未知转义只去掉反斜杠。
 */
static void ics_unescape(char *s, size_t cap)
{
    size_t r = 0;
    size_t w = 0;

    while (s[r] != '\0' && w + 1 < cap) {
        if (s[r] == '\\' && s[r + 1] != '\0') {
            const char n = s[r + 1];
            s[w++] = (n == 'n' || n == 'N') ? ' ' : n;
            r += 2;
            continue;
        }
        s[w++] = s[r++];
    }
    s[w] = '\0';
}

/**
 * @brief 拷贝字符串并按容量截断，**不会把一个 UTF-8 多字节字符切成两半**。
 *
 * 做法：先按 cap-1 硬拷，再回退到最后一个字符的首字节；如果该字符的完整
 * 序列放不进容量，就整个丢掉（宁可少一个字，也不产生非法 UTF-8）。
 */
static void utf8_copy(char *dst, size_t cap, const char *src)
{
    if (cap == 0) {
        return;
    }
    size_t n = strlen(src);
    if (n > cap - 1) {
        n = cap - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
    if (n == 0) {
        return;
    }

    size_t pos = n;
    while (pos > 0 && ((unsigned char)dst[pos - 1] & 0xC0u) == 0x80u) {
        pos--;                          /* 跳过续字节，找到首字节之后的位置 */
    }
    if (pos == 0) {
        dst[0] = '\0';                  /* 整串都是续字节：非法输入，直接清空 */
        return;
    }
    const unsigned char lead = (unsigned char)dst[pos - 1];
    size_t need = 1;
    if (lead >= 0xF0) {
        need = 4;
    } else if (lead >= 0xE0) {
        need = 3;
    } else if (lead >= 0xC0) {
        need = 2;
    }
    if (pos - 1 + need > n) {
        dst[pos - 1] = '\0';            /* 最后一个字符不完整：丢掉 */
    }
}

/** @brief 写 "YYYY-MM-DD"（手工格式化，避免 %d 带来的 -Wformat-truncation）。 */
static void fmt_date(char *dst, int32_t day)
{
    int y = 0;
    int m = 0;
    int d = 0;
    civil_from_days(day, &y, &m, &d);
    if (y < 1970) {
        y = 1970;
    }
    if (y > 2099) {
        y = 2099;
    }
    dst[0] = (char)('0' + (y / 1000) % 10);
    dst[1] = (char)('0' + (y / 100) % 10);
    dst[2] = (char)('0' + (y / 10) % 10);
    dst[3] = (char)('0' + y % 10);
    dst[4] = '-';
    dst[5] = (char)('0' + (m / 10) % 10);
    dst[6] = (char)('0' + m % 10);
    dst[7] = '-';
    dst[8] = (char)('0' + (d / 10) % 10);
    dst[9] = (char)('0' + d % 10);
    dst[10] = '\0';
}

/** @brief 写 "HH:MM"（minutes 为当天第几分钟，超界夹取）。 */
static void fmt_hm(char *dst, int minutes)
{
    if (minutes < 0) {
        minutes = 0;
    }
    if (minutes > 23 * 60 + 59) {
        minutes = 23 * 60 + 59;
    }
    const int hh = minutes / 60;
    const int mm = minutes % 60;
    dst[0] = (char)('0' + (hh / 10) % 10);
    dst[1] = (char)('0' + hh % 10);
    dst[2] = ':';
    dst[3] = (char)('0' + (mm / 10) % 10);
    dst[4] = (char)('0' + mm % 10);
    dst[5] = '\0';
}

/* ==========================================================================
 * 5. 结果写入：排序 + 去重 + 容量截断
 * ========================================================================== */

/** @brief (date, start, title) 升序比较（与需求里的排序键一致）。 */
static bool ev_less(const sched_event_t *a, const sched_event_t *b)
{
    int c = strcmp(a->date, b->date);
    if (c != 0) {
        return c < 0;
    }
    c = strcmp(a->start, b->start);
    if (c != 0) {
        return c < 0;
    }
    return strcmp(a->title, b->title) < 0;
}

static bool ev_same(const sched_event_t *a, const sched_event_t *b)
{
    return strcmp(a->date, b->date) == 0 &&
           strcmp(a->start, b->start) == 0 &&
           strcmp(a->title, b->title) == 0;
}

/**
 * @brief 把一条实例插入结果数组。
 *
 * · 同 (date,start,title) 只保留第一条（去重，不计 dropped_cap）；
 * · 没满：插入到有序位置；
 * · 已满：只有比当前最后一条更早的才顶掉最后一条（保证留下的是窗口内
 *   最早的 cap 条），否则直接丢弃；两种情况都计 dropped_cap。
 */
static void insert_event(ics_ctx_t *c, const sched_event_t *ev)
{
    for (size_t i = 0; i < c->n; i++) {
        if (ev_same(&c->out[i], ev)) {
            return;
        }
    }

    if (c->n < c->cap) {
        size_t pos = c->n;
        while (pos > 0 && ev_less(ev, &c->out[pos - 1])) {
            c->out[pos] = c->out[pos - 1];
            pos--;
        }
        c->out[pos] = *ev;
        c->n++;
        return;
    }

    /* 已满：比最后一条早才替换，随后重新冒泡到正确位置 */
    if (ev_less(ev, &c->out[c->n - 1])) {
        c->out[c->n - 1] = *ev;
        size_t pos = c->n - 1;
        while (pos > 0 && ev_less(&c->out[pos], &c->out[pos - 1])) {
            const sched_event_t tmp = c->out[pos];
            c->out[pos] = c->out[pos - 1];
            c->out[pos - 1] = tmp;
            pos--;
        }
    }
    c->st->dropped_cap++;
}

/** @brief EXDATE 是否命中某个实例（日期必须相同；EXDATE 带时间时还要比时间）。 */
static bool instance_excluded(int32_t day, int minutes)
{
    for (int i = 0; i < s_ex_count; i++) {
        if (s_ex[i].day != day) {
            continue;
        }
        if (!s_ex[i].has_time || s_ex[i].minutes == minutes) {
            return true;
        }
    }
    return false;
}

/* ==========================================================================
 * 6. 单条实例 → sched_event_t
 * ========================================================================== */

static void emit_instance(ics_ctx_t *c, int32_t day, int minutes, int dur_min, bool all_day)
{
    sched_event_t ev;
    memset(&ev, 0, sizeof(ev));
    ev.id = 0;                          /* 由 scheduler_replace_all 分配 */
    ev.remind_min = 0;
    ev.all_day = all_day;
    fmt_date(ev.date, day);

    if (all_day) {
        ev.start[0] = '\0';
        ev.end[0] = '\0';
    } else {
        fmt_hm(ev.start, minutes);
        const int end_min = minutes + dur_min;
        if (end_min >= 24 * 60) {
            /* 跨天：日程模型只有 HH:MM、没有日期偏移，end 截到 23:59 */
            fmt_hm(ev.end, 24 * 60 - 1);
        } else {
            fmt_hm(ev.end, end_min);
        }
    }

    utf8_copy(ev.title, sizeof(ev.title), s_ev.summary);
    if (ev.title[0] == '\0') {
        (void)strlcpy(ev.title, "未命名", sizeof(ev.title));
    }
    utf8_copy(ev.location, sizeof(ev.location), s_ev.location);

    insert_event(c, &ev);
}

/* ==========================================================================
 * 7. RRULE
 * ========================================================================== */

typedef struct {
    int     freq;               /* ICS_FREQ_* */
    int     interval;           /* 1..52 */
    int     count;              /* 0 = 未指定 */
    bool    has_until;
    int32_t until_day;
    int     until_min;
    bool    until_has_time;
    uint8_t byday_mask;         /* bit0=MO … bit6=SU；0 = 未指定 */
    int     bymonthday;         /* 0 = 未指定 */
} ics_rrule_t;

/** @brief 两位星期码 → 0(周一)..6(周日)；不认识返回 -1。 */
static int day_code_to_index(const char *s, size_t n)
{
    static const char *codes[7] = { "MO", "TU", "WE", "TH", "FR", "SA", "SU" };

    if (n != 2) {
        return -1;
    }
    for (int i = 0; i < 7; i++) {
        if (ascii_lower(s[0]) == ascii_lower(codes[i][0]) &&
            ascii_lower(s[1]) == ascii_lower(codes[i][1])) {
            return i;
        }
    }
    return -1;
}

/**
 * @brief 解析 RRULE。
 * @return false 表示含不支持/非法的参数（调用方计入 unsupported_rrule 并跳过 VEVENT）。
 */
static bool rrule_parse(const char *s, ics_rrule_t *r)
{
    memset(r, 0, sizeof(*r));
    r->interval = 1;

    const char *p = s;
    while (*p != '\0') {
        const char *semi = strchr(p, ';');
        const size_t len = semi ? (size_t)(semi - p) : strlen(p);
        if (len > 0) {
            size_t eq = 0;
            while (eq < len && p[eq] != '=') {
                eq++;
            }
            if (eq == 0 || eq >= len) {
                return false;           /* 裸 token / 空 key：不支持 */
            }
            const char *val = p + eq + 1;
            const size_t vlen = len - eq - 1;

            if (name_eq(p, eq, "FREQ")) {
                if (name_eq(val, vlen, "DAILY")) {
                    r->freq = ICS_FREQ_DAILY;
                } else if (name_eq(val, vlen, "WEEKLY")) {
                    r->freq = ICS_FREQ_WEEKLY;
                } else if (name_eq(val, vlen, "MONTHLY")) {
                    r->freq = ICS_FREQ_MONTHLY;
                } else {
                    return false;       /* YEARLY/HOURLY/MINUTELY… 不支持 */
                }
            } else if (name_eq(p, eq, "INTERVAL")) {
                int v = 0;
                if (!digits_n(val, vlen, &v) || v < 1 || v > 52) {
                    return false;
                }
                r->interval = v;
            } else if (name_eq(p, eq, "COUNT")) {
                int v = 0;
                if (!digits_n(val, vlen, &v) || v < 1) {
                    return false;
                }
                r->count = v;
            } else if (name_eq(p, eq, "UNTIL")) {
                ics_dt_t d;
                if (!dt_parse(val, vlen, false, &d)) {
                    return false;
                }
                r->has_until = true;
                r->until_day = days_from_civil(d.y, d.m, d.d);
                r->until_has_time = d.has_time;
                r->until_min = d.hh * 60 + d.mm;
            } else if (name_eq(p, eq, "BYDAY")) {
                uint8_t mask = 0;
                size_t i = 0;
                while (i < vlen) {
                    size_t j = i;
                    while (j < vlen && val[j] != ',') {
                        j++;
                    }
                    const int bit = day_code_to_index(val + i, j - i);
                    if (bit < 0) {
                        return false;   /* ±nMO / 空值：不支持 */
                    }
                    mask |= (uint8_t)(1u << bit);
                    i = (j < vlen) ? j + 1 : j;
                }
                if (mask == 0) {
                    return false;
                }
                r->byday_mask = mask;
            } else if (name_eq(p, eq, "BYMONTHDAY")) {
                int v = 0;
                if (!digits_n(val, vlen, &v) || v < 1 || v > 31) {
                    return false;       /* 负数/多值：不支持 */
                }
                r->bymonthday = v;
            } else if (name_eq(p, eq, "WKST")) {
                /* 忽略：周窗口固定按周一为起点 */
            } else {
                return false;           /* BYHOUR/BYSETPOS/BYYEARDAY… 不支持 */
            }
        }
        if (semi == NULL) {
            break;
        }
        p = semi + 1;
    }
    if (r->freq == 0) {
        return false;
    }
    /* 拒绝当前展开器不支持的 FREQ/BYDAY/BYMONTHDAY 组合，避免静默错误展开 */
    if (r->freq == ICS_FREQ_DAILY && (r->byday_mask != 0 || r->bymonthday != 0)) {
        return false;
    }
    if (r->freq == ICS_FREQ_WEEKLY && r->bymonthday != 0) {
        return false;
    }
    if (r->freq == ICS_FREQ_MONTHLY && r->byday_mask != 0) {
        return false;
    }
    return true;
}

/** @brief 实例是否已经超过 UNTIL（UNTIL 之后停止）。 */
static bool inst_after_until(const ics_rrule_t *r, bool all_day, int32_t day, int minutes)
{
    if (!r->has_until) {
        return false;
    }
    if (day != r->until_day) {
        return day > r->until_day;
    }
    if (!r->until_has_time || all_day) {
        return false;                   /* 同一天且 UNTIL 只有日期：不超 */
    }
    return minutes > r->until_min;
}

/** @brief DAILY：按 interval 天步进；窗口前的整段用除法一次跳过（COUNT 仍按实消耗）。 */
static void expand_daily(ics_ctx_t *c, const ics_rrule_t *r, int32_t ds_day,
                         int ds_min, bool all_day, int dur)
{
    const int interval = r->interval;
    int32_t day = ds_day;
    int occ = 1;                        /* DTSTART 本身是第 1 个实例 */

    if (day < c->win_start) {
        const int32_t gap = c->win_start - day;
        const int32_t skip = (gap + interval - 1) / interval;
        if (r->count > 0 && occ + (int)skip > r->count) {
            return;                     /* 剩下的实例全部在窗口之前 */
        }
        day += skip * interval;
        occ += (int)skip;
    }

    bool capped = true;
    for (int iter = 0; iter < ICS_MAX_ITER; iter++) {
        if (day >= c->win_end) {
            capped = false;
            break;
        }
        if (r->count > 0 && occ > r->count) {
            capped = false;
            break;
        }
        if (inst_after_until(r, all_day, day, ds_min)) {
            capped = false;
            break;
        }
        c->st->expanded++;
        if (!instance_excluded(day, ds_min)) {
            emit_instance(c, day, ds_min, dur, all_day);
        }
        day += interval;
        occ++;
    }
    if (capped) {
        c->st->skipped_invalid++;
        ESP_LOGW(TAG, "DAILY 展开超过 %d 次迭代，已截断：%s", ICS_MAX_ITER, s_ev.summary);
    }
}

/** @brief WEEKLY：以周一为周起点，按 BYDAY（缺省用 DTSTART 的星期）展开。 */
static void expand_weekly(ics_ctx_t *c, const ics_rrule_t *r, int32_t ds_day,
                          int ds_min, bool all_day, int dur)
{
    const int wd = monday_index(ds_day);
    int32_t week = ds_day - wd;         /* 含 DTSTART 的那一周的周一 */
    uint8_t mask = r->byday_mask;
    if (mask == 0) {
        mask = (uint8_t)(1u << wd);
    }
    int occ = 1;
    bool capped = true;

    for (int iter = 0; iter < ICS_MAX_ITER; iter++) {
        if (week >= c->win_end) {
            capped = false;
            break;
        }
        bool stop = false;
        for (int i = 0; i < 7 && !stop; i++) {
            if (((mask >> i) & 1u) == 0) {
                continue;
            }
            const int32_t day = week + (int32_t)i;
            if (day < ds_day) {
                continue;               /* DTSTART 之前不算实例 */
            }
            if (day >= c->win_end) {
                stop = true;            /* 后面只会更晚 */
                break;
            }
            if (r->count > 0 && occ > r->count) {
                stop = true;
                break;
            }
            if (inst_after_until(r, all_day, day, ds_min)) {
                stop = true;
                break;
            }
            if (day >= c->win_start) {
                c->st->expanded++;
                if (!instance_excluded(day, ds_min)) {
                    emit_instance(c, day, ds_min, dur, all_day);
                }
            }
            occ++;
        }
        if (stop) {
            capped = false;
            break;
        }
        week += 7 * r->interval;
    }
    if (capped) {
        c->st->skipped_invalid++;
        ESP_LOGW(TAG, "WEEKLY 展开超过 %d 次迭代，已截断：%s", ICS_MAX_ITER, s_ev.summary);
    }
}

/** @brief MONTHLY：按 interval 个月步进，日期取 BYMONTHDAY 或 DTSTART 的日。 */
static void expand_monthly(ics_ctx_t *c, const ics_rrule_t *r, int32_t ds_day,
                           int ds_min, bool all_day, int dur)
{
    int y = 0;
    int m = 0;
    int d = 0;
    civil_from_days(ds_day, &y, &m, &d);
    const int target_day = (r->bymonthday > 0) ? r->bymonthday : d;
    int occ = 1;
    bool capped = true;

    for (int iter = 0; iter < ICS_MAX_ITER; iter++) {
        const int dim = days_in_month(y, m);
        if (target_day > dim) {
            /* 该月没有这一天（如 2 月 31 日）：跳过，不消耗 COUNT */
            c->st->skipped_invalid++;
        } else {
            const int32_t day = days_from_civil(y, m, 1) + (target_day - 1);
            if (day < ds_day) {
                /* BYMONTHDAY 可能落在 DTSTART 同月更早的一天：不是实例，也不耗 COUNT。 */
            } else {
                if (r->count > 0 && occ > r->count) {
                    capped = false;
                    break;
                }
                if (inst_after_until(r, all_day, day, ds_min)) {
                    capped = false;
                    break;
                }
                if (day >= c->win_end) {
                    capped = false;
                    break;
                }
                if (day >= c->win_start) {
                    c->st->expanded++;
                    if (!instance_excluded(day, ds_min)) {
                        emit_instance(c, day, ds_min, dur, all_day);
                    }
                }
                occ++;
            }
        }

        const int total = y * 12 + (m - 1) + r->interval;
        y = total / 12;
        m = total % 12 + 1;
        if (y > 2099) {
            capped = false;
            break;
        }
    }
    if (capped) {
        c->st->skipped_invalid++;
        ESP_LOGW(TAG, "MONTHLY 展开超过 %d 次迭代，已截断：%s", ICS_MAX_ITER, s_ev.summary);
    }
}

static void expand_rrule(ics_ctx_t *c, const ics_rrule_t *r, int32_t ds_day,
                         int ds_min, bool all_day, int dur)
{
    /* UNTIL 早于窗口：整个 VEVENT 都落在窗口之前，没有任何可导入实例 */
    if (r->has_until && r->until_day < c->win_start) {
        return;
    }

    switch (r->freq) {
    case ICS_FREQ_DAILY:
        expand_daily(c, r, ds_day, ds_min, all_day, dur);
        break;
    case ICS_FREQ_WEEKLY:
        expand_weekly(c, r, ds_day, ds_min, all_day, dur);
        break;
    case ICS_FREQ_MONTHLY:
        expand_monthly(c, r, ds_day, ds_min, all_day, dur);
        break;
    default:
        c->st->unsupported_rrule++;
        break;
    }
}

/* ==========================================================================
 * 8. VEVENT：收尾（解析 DTSTART/DTEND/DURATION → 展开 → 写结果）
 * ========================================================================== */

/** @brief EXDATE 串（逗号分隔，可多行累加）→ s_ex[]。 */
static void exdate_prepare(void)
{
    s_ex_count = 0;
    const char *p = s_ev.exdate;

    while (*p != '\0' && s_ex_count < ICS_MAX_EXDATE) {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        while (len > 0 && (*p == ' ' || *p == '\t')) {
            p++;
            len--;
        }
        while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) {
            len--;
        }

        ics_dt_t dt;
        if (dt_parse(p, len, false, &dt) && dt.valid) {
            s_ex[s_ex_count].day = days_from_civil(dt.y, dt.m, dt.d);
            s_ex[s_ex_count].minutes = dt.hh * 60 + dt.mm;
            s_ex[s_ex_count].has_time = dt.has_time;
            s_ex_count++;
        }
        if (comma == NULL) {
            break;
        }
        p = comma + 1;
    }
}

/** @brief 计算实例时长（分钟）；*bad 表示 DTEND 早于 DTSTART 之类的非法输入。 */
static int event_duration_min(const ics_ev_t *e, bool *bad)
{
    *bad = false;
    if (e->all_day) {
        return 0;
    }
    if (e->has_dtend && e->dtend.valid) {
        const int32_t ds = days_from_civil(e->dtstart.y, e->dtstart.m, e->dtstart.d);
        const int32_t de = days_from_civil(e->dtend.y, e->dtend.m, e->dtend.d);
        const int diff = (int)((de - ds) * 1440 +
                               (e->dtend.hh * 60 + e->dtend.mm) -
                               (e->dtstart.hh * 60 + e->dtstart.mm));
        if (diff < 0) {
            *bad = true;
            return 0;
        }
        return (diff > 24 * 60) ? 24 * 60 : diff;
    }
    if (e->has_duration) {
        return e->duration_min;
    }
    return ICS_DEFAULT_MIN;
}

static void finish_event(ics_ctx_t *c)
{
    if (!s_ev.active) {
        return;
    }
    s_ev.active = false;

    if (!s_ev.has_dtstart) {
        return;                         /* 没有 DTSTART 的 VEVENT 没有实例 */
    }
    if (!s_ev.dtstart.valid || s_ev.bad_value) {
        c->st->skipped_invalid++;
        return;
    }

    bool bad = false;
    const int dur = event_duration_min(&s_ev, &bad);
    if (bad) {
        c->st->skipped_invalid++;
        return;
    }

    /* 反转义只做一次：展开时每条实例都复用同一个已反转义的缓冲 */
    ics_unescape(s_ev.summary, sizeof(s_ev.summary));
    ics_unescape(s_ev.location, sizeof(s_ev.location));
    exdate_prepare();

    const int32_t ds_day = days_from_civil(s_ev.dtstart.y, s_ev.dtstart.m, s_ev.dtstart.d);
    const int ds_min = s_ev.dtstart.hh * 60 + s_ev.dtstart.mm;
    const bool all_day = s_ev.all_day || !s_ev.dtstart.has_time;

    if (s_ev.has_rrule) {
        ics_rrule_t r;
        if (!rrule_parse(s_ev.rrule, &r)) {
            c->st->unsupported_rrule++;
            ESP_LOGD(TAG, "跳过不支持的 RRULE: %s", s_ev.rrule);
            return;
        }
        expand_rrule(c, &r, ds_day, ds_min, all_day, dur);
        return;
    }

    /* 单次事件：只在窗口内导入 */
    if (ds_day < c->win_start || ds_day >= c->win_end) {
        return;
    }
    c->st->expanded++;
    if (!instance_excluded(ds_day, ds_min)) {
        emit_instance(c, ds_day, ds_min, dur, all_day);
    }
}

/* ==========================================================================
 * 9. 属性行 → 状态机
 * ========================================================================== */

static void reset_event(void)
{
    memset(&s_ev, 0, sizeof(s_ev));
}

/* 定义在文件末尾（第 10 节），这里先声明给属性行处理用 */
static bool duration_parse(const char *s, size_t n, int *out_min);

static void handle_line(const char *line, ics_ctx_t *c)
{
    /* RFC 5545：跳过引号内的 ':'（例如 TZID="(UTC+08:00) Beijing"） */
    size_t colon = 0;
    bool in_quote = false;
    while (line[colon] != '\0') {
        if (line[colon] == '"') {
            in_quote = !in_quote;
        } else if (line[colon] == ':' && !in_quote) {
            break;
        }
        colon++;
    }
    if (line[colon] != ':') {
        return;                         /* 没有 ':'：不是有效属性 */
    }

    size_t name_end = 0;
    while (name_end < colon && line[name_end] != ';') {
        name_end++;
    }
    const char *params = (name_end < colon) ? (line + name_end + 1) : NULL;
    const size_t params_len = params ? (colon - name_end - 1) : 0;
    const char *value = line + colon + 1;
    const size_t value_len = strlen(value);

    if (name_eq(line, name_end, "BEGIN")) {
        if (!s_ev.active && name_eq(value, value_len, "VEVENT")) {
            reset_event();
            s_ev.active = true;
            c->st->parsed_vevents++;
        } else if (s_ev.active) {
            /* 忽略 VEVENT 内部子组件（如 VALARM），防止其 SUMMARY/DURATION 覆盖事件 */
            s_ev.sub_depth++;
        }
        return;
    }
    if (name_eq(line, name_end, "END")) {
        if (s_ev.active && s_ev.sub_depth > 0) {
            s_ev.sub_depth--;
        } else if (s_ev.active && name_eq(value, value_len, "VEVENT")) {
            finish_event(c);
        }
        return;
    }
    if (!s_ev.active || s_ev.sub_depth > 0) {
        return;
    }

    if (name_eq(line, name_end, "DTSTART")) {
        const bool force_date = params && param_match(params, params_len, "VALUE", "DATE");
        s_ev.has_dtstart = true;
        if (!dt_parse(value, value_len, force_date, &s_ev.dtstart) || !s_ev.dtstart.valid) {
            s_ev.bad_value = true;
            return;
        }
        s_ev.all_day = force_date || !s_ev.dtstart.has_time;
        return;
    }
    if (name_eq(line, name_end, "DTEND")) {
        const bool force_date = params && param_match(params, params_len, "VALUE", "DATE");
        s_ev.has_dtend = true;
        if (!dt_parse(value, value_len, force_date, &s_ev.dtend) || !s_ev.dtend.valid) {
            s_ev.bad_value = true;
        }
        return;
    }
    if (name_eq(line, name_end, "DURATION")) {
        int minutes = 0;
        if (!duration_parse(value, value_len, &minutes)) {
            s_ev.bad_value = true;
            return;
        }
        s_ev.has_duration = true;
        s_ev.duration_min = minutes;
        return;
    }
    if (name_eq(line, name_end, "SUMMARY")) {
        utf8_copy(s_ev.summary, sizeof(s_ev.summary), value);
        return;
    }
    if (name_eq(line, name_end, "LOCATION")) {
        utf8_copy(s_ev.location, sizeof(s_ev.location), value);
        return;
    }
    if (name_eq(line, name_end, "RRULE")) {
        s_ev.has_rrule = true;
        utf8_copy(s_ev.rrule, sizeof(s_ev.rrule), value);
        return;
    }
    if (name_eq(line, name_end, "EXDATE")) {
        const size_t cur = strlen(s_ev.exdate);
        if (cur > 0 && cur + 1 < sizeof(s_ev.exdate)) {
            s_ev.exdate[cur] = ',';
            s_ev.exdate[cur + 1] = '\0';
        }
        utf8_copy(s_ev.exdate + strlen(s_ev.exdate),
                  sizeof(s_ev.exdate) - strlen(s_ev.exdate), value);
        return;
    }
    if (name_eq(line, name_end, "UID")) {
        /* 只解析不留用：去重按 (date,start,title)，UID 不参与导入 */
        utf8_copy(s_ev.uid, sizeof(s_ev.uid), value);
        return;
    }
    /* 其它属性（DTSTAMP/CLASS/DESCRIPTION…）按需求忽略 */
}

/* ==========================================================================
 * 10. 对外接口
 * ========================================================================== */

/** @brief 解析 DURATION：支持 P#D、PT#H、PT#M 以及组合（PT1H30M / P1DT2H）。 */
static bool duration_parse(const char *s, size_t n, int *out_min)
{
    size_t i = 0;
    int total = 0;
    bool any = false;

    if (n == 0 || (s[0] != 'P' && s[0] != 'p')) {
        return false;
    }
    i = 1;
    bool in_time = false;

    while (i < n) {
        if (s[i] == 'T' || s[i] == 't') {
            in_time = true;
            i++;
            continue;
        }
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
        int v = 0;
        while (i < n && s[i] >= '0' && s[i] <= '9') {
            v = v * 10 + (s[i] - '0');
            i++;
            if (v > 100000) {
                return false;
            }
        }
        if (i >= n) {
            return false;               /* 数字后面必须有单位 */
        }
        const char u = s[i++];
        if (!in_time) {
            if (u == 'D' || u == 'd') {
                total += v * 24 * 60;
            } else if (u == 'W' || u == 'w') {
                total += v * 7 * 24 * 60;
            } else {
                return false;           /* 年/月不精确，不支持 */
            }
        } else {
            if (u == 'H' || u == 'h') {
                total += v * 60;
            } else if (u == 'M' || u == 'm') {
                total += v;
            } else if (u == 'S' || u == 's') {
                total += v / 60;
            } else {
                return false;
            }
        }
        any = true;
        if (total > 7 * 24 * 60) {
            return false;               /* 超过 7 天视为异常输入 */
        }
    }
    if (!any) {
        return false;
    }
    *out_min = total;
    return true;
}

esp_err_t ical_import_file(const char *path, int window_days,
                           sched_event_t *out, size_t out_cap, ical_stats_t *st)
{
    if (path == NULL || st == NULL || (out == NULL && out_cap > 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (out_cap == 0) {
        return ESP_ERR_INVALID_SIZE;    /* 需求：容量为 0 属于"尺寸"错误 */
    }
    if (window_days <= 0 || window_days > ICS_MAX_DAYS) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(st, 0, sizeof(*st));
    st->window_days = window_days;

    /* 窗口：今天 00:00 起 window_days 天（含当天） */
    const time_t now = time(NULL);
    struct tm lt;
    if (now <= 0 || localtime_r(&now, &lt) == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const int today_y = lt.tm_year + 1900;
    if (today_y < ICS_MIN_YEAR) {
        ESP_LOGW(TAG, "系统时间未同步（%d），拒绝导入", today_y);
        return ESP_ERR_INVALID_ARG;
    }
    int today_m = lt.tm_mon + 1;
    int today_d = lt.tm_mday;
    if (today_m < 1 || today_m > 12 || today_d < 1 || today_d > 31) {
        return ESP_ERR_INVALID_ARG;
    }
    const int32_t today = days_from_civil(today_y, today_m, today_d);
    const int32_t win_end = today + window_days;

    ics_ctx_t ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.out = out;
    ctx.cap = out_cap;
    ctx.n = 0;
    ctx.st = st;
    ctx.win_start = today;
    ctx.win_end = win_end;

    fmt_date(st->window_from, today);
    fmt_date(st->window_to, win_end - 1);

    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        ESP_LOGW(TAG, "打不开 %s", path);
        return ESP_ERR_NOT_FOUND;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return ESP_FAIL;
    }
    const long size = ftell(f);
    if (size < 0) {
        fclose(f);
        return ESP_FAIL;
    }
    if (size > ICS_MAX_BYTES) {
        fclose(f);
        ESP_LOGW(TAG, "ICS 超过 %d 字节：%ld", ICS_MAX_BYTES, size);
        return ESP_ERR_INVALID_SIZE;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return ESP_FAIL;
    }

    reset_event();
    s_ex_count = 0;

    char line[ICS_LINE_MAX];
    bool first = true;
    while (read_logical_line(f, line, sizeof(line))) {
        if (first) {
            first = false;
            /* 跳过 UTF-8 BOM（Windows 记事本另存的 .ics 常带） */
            if ((unsigned char)line[0] == 0xEF && (unsigned char)line[1] == 0xBB &&
                (unsigned char)line[2] == 0xBF) {
                memmove(line, line + 3, strlen(line + 3) + 1);
            }
        }
        handle_line(line, &ctx);
    }
    const bool read_failed = ferror(f) != 0;
    const bool close_failed = fclose(f) != 0;
    if (read_failed || close_failed) {
        /* fgets() 遇到 I/O 错误也返回 NULL，不能把它当正常 EOF 导入半份日程。 */
        ESP_LOGE(TAG, "读取 %s 中途失败，放弃本次导入", path);
        return ESP_FAIL;
    }

    st->imported = (int)ctx.n;
    ESP_LOGI(TAG, "ICS 解析完成：VEVENT %d，窗口内 %d，写入 %d，截断 %d，"
                  "不支持 %d，跳过 %d，窗口 %s~%s",
             st->parsed_vevents, st->expanded, st->imported, st->dropped_cap,
             st->unsupported_rrule, st->skipped_invalid,
             st->window_from, st->window_to);

    if (st->imported == 0) {
        return ESP_ERR_NOT_FOUND;
    }
    return ESP_OK;
}

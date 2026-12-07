/**
 * @file scheduler.c
 * @brief 日程存储与查询实现（NVS blob + 静态内存缓存 + 递归互斥锁）。
 *
 * NVS 布局（分区 "sched2"，命名空间 "sched"）：
 *   · "events"  : blob，sched_event_t 数组，字节数 = s_count * sizeof(sched_event_t)。
 *                 s_count == 0 时该键被删除。
 *   · "next_id" : u16，下一个可用的日程 id（从 1 递增，回绕时跳过 0）。
 *   · "seeded"  : u8，演示数据是否已经灌过。有了它，用户清空日程后重启
 *                 不会又被塞进 3 条演示数据。
 *
 * ★ 旧分区 "sched"（32KB）保留在原来的偏移上，只读不写：
 *   早期固件把日程存在 "sched" 分区里（板上已有 194 条真实日程）。现在
 *   课表改用 2MB 的 "sched2"，首次启动如果 sched2 里没有 "events" 键，
 *   会把旧分区的 events/next_id/seeded 一次性复制进 sched2，然后**不再
 *   触碰旧分区**。迁移失败只告警，绝不擦除旧分区。
 *
 * 注意：blob 直接存结构体数组，不做跨版本兼容。init 时会校验
 *       blob 长度是否为 sizeof(sched_event_t) 的整数倍，长度不对就丢弃重建；
 *       即使长度正确，也会逐条校验字段，损坏的条目直接丢掉。
 *
 * 加锁约定：凡带 _locked 语义的内部函数（persist_*、seed_demo_events、
 *           drop_invalid_entries 等）都要求调用方已经持有 s_mux。
 */

#include "scheduler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "sched";

/* ==========================================================================
 * 内部常量
 * ========================================================================== */
#define NVS_NAMESPACE       "sched"     /* 该分区内的命名空间 */
#define NVS_PARTITION       "sched2"    /* ★ 课表专用 NVS 分区（2MB，见 partitions.csv） */
#define NVS_PARTITION_LEGACY "sched"    /* 旧课表分区（32KB）：只读，首次启动迁移用 */

/* --------------------------------------------------------------------------
 * ★ 课表为什么用**自己的** NVS 分区，而不是跟别人挤 "nvs" 分区
 *
 *   一学期课表展开后是 194 条 ≈ 17KB blob，而 IDF 默认的 nvs 分区只有 24KB，
 *   实测已用 853/1280 entry（WiFi 凭据、PHY 校准、和风配置都在里面），
 *   只剩 13.6KB —— 写课表必然 ESP_ERR_NVS_NOT_ENOUGH_SPACE。
 *
 *   第一版我把 nvs 分区从 0x6000 扩到 0x7000，并把 otadata / phy_init /
 *   coredump 的偏移一起后移。**结果 HTTPS 证书验签开始失败**：
 *       esp-x509-crt-bundle: PSA signature verification failed (-141)
 *   同样的代码、同样的 API Host 在此之前一直是好的 —— 挪动已有分区会牵连
 *   PHY 校准 / 安全存储这类按分区表查表的东西，排查成本极高。
 *
 *   所以现在改成：**不动任何已有分区**，在 coredump 之后追加一个 32KB 的
 *   nvs 型分区专门放课表。附带好处是隔离：课表写满/写坏都不影响主 NVS 里
 *   的 WiFi 凭据。
 *
 *   后来 32KB 也偏紧（只剩约 15KB 余量，NVS 页回收很容易失败），于是把
 *   storage 那个从没用过的 2MB SPIFFS 分区改成了 "sched2"（NVS 型），
 *   容量从 32KB 升到 2MB。旧 "sched" 分区原样保留、只读，用来做一次性迁移：
 *   不然已经存了 194 条日程的板子升级后会看到空课表。
 * -------------------------------------------------------------------------- */
#define NVS_KEY_EVENTS      "events"    /* 日程数组 blob */
#define NVS_KEY_NEXT_ID     "next_id"   /* 下一个可用 id */
#define NVS_KEY_SEEDED      "seeded"    /* 内置课表是否已灌入标志 */

/* --------------------------------------------------------------------------
 * 内置课表（components/app_core/course_table.c，由 tools/ics_to_schedule.py 生成）
 *
 * 用 __has_include 判断它是否存在，而不是无条件 extern：
 * 生成器没跑过时应该只是"没有课表"（正常启动、界面显示暂无日程），
 * 而不是链接失败。这样删掉 course_table.c 也能编译。
 * -------------------------------------------------------------------------- */
#if defined(__has_include)
#  if __has_include("course_table.c")
#    define HAS_COURSE_TABLE 1
#  endif
#endif

#ifdef HAS_COURSE_TABLE
extern const sched_event_t g_course_table[];
extern const uint16_t      g_course_table_len;
#else
#  define g_course_table_len 0
#endif

#define SCHED_LOCK_TIMEOUT_MS   2000    /* 内部加锁超时（毫秒） */

/** 早于该 Unix 时间戳（2020-09-13）说明系统时间还没同步，不能用来算"今天"。 */
#define SCHED_TIME_MIN_VALID    1600000000L

#include "esp_attr.h"
/* ==========================================================================
 * 内部状态
 * ========================================================================== */
static EXT_RAM_BSS_ATTR sched_event_t s_events[SCHED_MAX_EVENTS]; /* 内存缓存，放 PSRAM 省 17.6KB 内部 RAM */
static uint8_t           s_count   = 0;                 /* 实际条数 */
static uint16_t          s_next_id = 1;                 /* 下一个可用 id，0 为无效保留值 */
static bool              s_seeded  = false;             /* 演示数据是否已灌入 */
static bool              s_ready   = false;             /* scheduler_init 是否已完成 */
static SemaphoreHandle_t s_mux     = NULL;              /* 保护上面所有字段 + NVS 写 */

/* ==========================================================================
 * 锁
 * ========================================================================== */
static bool lock(int ms)
{
    return s_mux && xSemaphoreTakeRecursive(s_mux, pdMS_TO_TICKS(ms)) == pdTRUE;
}

static void unlock(void)
{
    if (s_mux) {
        xSemaphoreGiveRecursive(s_mux);
    }
}

/* ==========================================================================
 * 字符串 / 日期时间小工具
 * ========================================================================== */

/** @brief 有界求长：最多看 max 个字符，允许 src 没有结尾 '\0'（不会越界读）。 */
static size_t bounded_len(const char *s, size_t max)
{
    size_t n = 0;
    if (s == NULL) {
        return 0;
    }
    while (n < max && s[n] != '\0') {
        n++;
    }
    return n;
}

/** @brief 安全拷贝字符串：最多 dst_size-1 字节，保证结尾 '\0'。
 *
 *  用 strlcpy 而不是 strncpy：
 *    strncpy 在源串长度 >= dst_size 时**不写终止符**，必须手工补，
 *    而且 GCC 15 会对这种"可能截断"的调用报 -Werror=stringop-truncation
 *    （IDF 6.1 默认把新警告当错误）。strlcpy 的语义就是"截断但一定终止"，
 *    既正确又不会触发该警告。 */
static void copy_str(char *dst, size_t dst_size, const char *src)
{
    if (dst_size == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    (void)strlcpy(dst, src, dst_size);
}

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

/** @brief 校验 "YYYY-MM-DD"：长度、分隔符、全数字、年月日范围（含闰年）。 */
static bool date_is_valid(const char *s)
{
    /* 用 LEN-1 做界，字面量 "2026-10-14"（11 字节含 NUL）也可安全读取 */
    if (bounded_len(s, SCHED_DATE_LEN - 1) != 10) {
        return false;
    }
    if (s[4] != '-' || s[7] != '-') {
        return false;
    }
    for (int i = 0; i < 10; i++) {
        if (i == 4 || i == 7) {
            continue;
        }
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }

    int y = 0;
    int m = 0;
    int d = 0;
    if (sscanf(s, "%4d-%2d-%2d", &y, &m, &d) != 3) {
        return false;
    }
    if (y < 1970 || y > 2099 || m < 1 || m > 12) {
        return false;
    }
    if (d < 1 || d > days_in_month(y, m)) {
        return false;
    }
    return true;
}

/** @brief 校验 "HH:MM"（00:00~23:59）；空串视为"未指定"，也算合法。 */
static bool time_is_valid(const char *s)
{
    const size_t len = bounded_len(s, SCHED_TIME_LEN - 1);
    if (len == 0) {
        return true;                    /* 空串 = 未指定 */
    }
    if (len != 5 || s[2] != ':') {
        return false;
    }
    for (int i = 0; i < 5; i++) {
        if (i == 2) {
            continue;
        }
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
    }

    int hh = 0;
    int mm = 0;
    if (sscanf(s, "%2d:%2d", &hh, &mm) != 2) {
        return false;
    }
    return (hh >= 0 && hh <= 23 && mm >= 0 && mm <= 59);
}

/** @brief 把已校验过的 "YYYY-MM-DD" 拆成 y/m/d。 */
static bool date_parse(const char *s, int *y, int *m, int *d)
{
    if (!date_is_valid(s)) {
        return false;
    }
    return sscanf(s, "%4d-%2d-%2d", y, m, d) == 3;
}

/** @brief 公历日期 → 距 1970-01-01 的天数（Howard Hinnant 算法，可跨月/跨年比较）。 */
static int32_t date_to_days(int y, int m, int d)
{
    y -= (m <= 2) ? 1 : 0;
    const int      era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);                                 /* [0, 399] */
    const unsigned doy = (unsigned)((153 * (m + ((m > 2) ? -3 : 9)) + 2) / 5 + d - 1); /* [0, 365] */
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;                     /* [0, 146096] */
    return (int32_t)era * 146097 + (int32_t)doe - 719468;
}

/* ==========================================================================
 * 条目校验与排序
 * ========================================================================== */

/** @brief 把外部传入的日程复制成"干净"的内部格式（截断字符串 + 校验）。 */
static bool event_sanitize(const sched_event_t *src, sched_event_t *dst)
{
    memset(dst, 0, sizeof(*dst));
    dst->id = 0;                        /* id 交给调用逻辑决定，不从这里带过来 */
    copy_str(dst->date, sizeof(dst->date), src->date);
    copy_str(dst->start, sizeof(dst->start), src->start);
    copy_str(dst->end, sizeof(dst->end), src->end);
    copy_str(dst->title, sizeof(dst->title), src->title);
    copy_str(dst->location, sizeof(dst->location), src->location);
    dst->remind_min = src->remind_min;
    dst->all_day    = src->all_day;

    if (dst->title[0] == '\0') {
        ESP_LOGW(TAG, "日程标题为空，拒绝写入");
        return false;
    }
    if (!date_is_valid(dst->date)) {
        ESP_LOGW(TAG, "日程日期非法: \"%s\"（应为 YYYY-MM-DD）", dst->date);
        return false;
    }
    if (!time_is_valid(dst->start)) {
        ESP_LOGW(TAG, "日程开始时间非法: \"%s\"（应为 HH:MM 或空串）", dst->start);
        return false;
    }
    if (!time_is_valid(dst->end)) {
        ESP_LOGW(TAG, "日程结束时间非法: \"%s\"（应为 HH:MM 或空串）", dst->end);
        return false;
    }
    return true;
}

/** @brief a 是否应排在 b 之前：全天事件优先，然后按开始时间升序。 */
static bool event_before(const sched_event_t *a, const sched_event_t *b)
{
    if (a->all_day != b->all_day) {
        return a->all_day;              /* 全天事件排最前 */
    }
    const int c = strcmp(a->start, b->start);
    if (c != 0) {
        return c < 0;
    }
    return strcmp(a->title, b->title) < 0;  /* 时间相同时按标题，保证顺序稳定 */
}

/** @brief 把 ev 插入已排好序的 dst[0..n-1]，条目少，用插入排序。 */
static void insert_sorted(sched_event_t *dst, uint8_t n, const sched_event_t *ev)
{
    uint8_t pos = n;
    while (pos > 0 && event_before(ev, &dst[pos - 1])) {
        dst[pos] = dst[pos - 1];
        pos--;
    }
    dst[pos] = *ev;
}

/* ==========================================================================
 * id 分配（内部函数都要求已持锁）
 * ========================================================================== */
static bool id_in_use(uint16_t id)
{
    for (uint8_t i = 0; i < s_count; i++) {
        if (s_events[i].id == id) {
            return true;
        }
    }
    return false;
}

/** @brief 分配一个新 id：从 s_next_id 递增，回绕时跳过 0，并跳过已占用的 id。 */
static uint16_t id_alloc(void)
{
    /* 最多 SCHED_MAX_EVENTS+1 次尝试就一定找得到空位：已占用 id 不会超过这个数 */
    for (int guard = 0; guard <= SCHED_MAX_EVENTS; guard++) {
        uint16_t id = s_next_id;
        if (id == 0) {
            id = 1;                     /* 回绕：0 是保留值 */
        }
        s_next_id = (uint16_t)(id + 1);
        if (!id_in_use(id)) {
            return id;
        }
    }
    ESP_LOGE(TAG, "id 分配失败：没有可用 id");
    return 0;
}

static int find_index(uint16_t id)
{
    for (uint8_t i = 0; i < s_count; i++) {
        if (s_events[i].id == id) {
            return (int)i;
        }
    }
    return -1;
}

/** @brief 在临时数组里按 id 查找（批量替换用，不碰全局 s_events）。 */
static int find_index_in(const sched_event_t *arr, size_t n, uint16_t id)
{
    for (size_t i = 0; i < n; i++) {
        if (arr[i].id == id) {
            return (int)i;
        }
    }
    return -1;
}

static bool id_in_array(const sched_event_t *arr, size_t n, uint16_t id)
{
    return find_index_in(arr, n, id) >= 0;
}

static uint16_t max_id(void)
{
    uint16_t mx = 0;
    for (uint8_t i = 0; i < s_count; i++) {
        if (s_events[i].id > mx) {
            mx = s_events[i].id;
        }
    }
    return mx;
}

/* ==========================================================================
 * NVS 持久化（内部函数都要求已持锁）
 * ========================================================================== */

/**
 * @brief 把给定数组整个写回 NVS（count==0 时删除 "events" 键）。
 *
 * 不读也不改全局 s_events：批量替换可以先把新数组持久化，成功后才替换内存。
 * mark_seeded=true 时在同一个 commit 里写 "seeded" 标志。
 */
static esp_err_t persist_events_ex(const sched_event_t *events, size_t count,
                                   uint16_t next_id, bool mark_seeded)
{
    if (count > SCHED_MAX_EVENTS || (count > 0 && events == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t h = 0;
    esp_err_t err = nvs_open_from_partition(NVS_PARTITION, NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "nvs_open(\"%s\") 失败: %s", NVS_NAMESPACE, esp_err_to_name(err));
        return err;
    }

    /* 打一次 NVS 容量，便于判断"装不下"到底是配额问题还是分区问题。
     * 这一步很值得留着：ESP_ERR_NVS_NOT_ENOUGH_SPACE 本身不告诉你
     * "还剩多少、需要多少"，没有这行日志就只能猜。 */
    {
        nvs_stats_t st;
        if (nvs_get_stats(NVS_PARTITION, &st) == ESP_OK) {
            ESP_LOGI(TAG, "NVS: 已用 %u / 共 %u 条（空闲 %u），命名空间 %u 个",
                     (unsigned)st.used_entries, (unsigned)st.total_entries,
                     (unsigned)st.free_entries, (unsigned)st.namespace_count);
        }
    }
    {
        size_t used = 0;
        if (nvs_get_used_entry_count(h, &used) == ESP_OK) {
            ESP_LOGI(TAG, "NVS 命名空间 \"%s\": 已用 %u 条",
                     NVS_NAMESPACE, (unsigned)used);
        }
        /* 本次要写的量：blob 里 32 字节 entry 装 32 字节数据，
         * 所以条数 ≈ 字节数/32（再加头与索引开销，约 1 条）。
         * 这两行配合上面的 free_entries，能直接算出"够不够"，
         * 不必再靠猜 ESP_ERR_NVS_NOT_ENOUGH_SPACE 的原因。 */
        ESP_LOGI(TAG, "本次要写 %u 条日程 = %u 字节（约需 %u 个 entry）",
                 (unsigned)count, (unsigned)(count * sizeof(sched_event_t)),
                 (unsigned)(count * sizeof(sched_event_t) / 32 + 1));
    }

    if (count == 0) {
        err = nvs_erase_key(h, NVS_KEY_EVENTS);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;               /* 本来就没有，算成功 */
        }
    } else {
        err = nvs_set_blob(h, NVS_KEY_EVENTS, events, count * sizeof(sched_event_t));
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "nvs_set_blob 失败: %s", esp_err_to_name(err));
        }
    }

    if (err == ESP_OK) {
        err = nvs_set_u16(h, NVS_KEY_NEXT_ID, next_id);
    }
    if (err == ESP_OK && mark_seeded) {
        err = nvs_set_u8(h, NVS_KEY_SEEDED, 1);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "日程持久化失败: %s", esp_err_to_name(err));
    }
    return err;
}

/** @brief 把当前内存数组写回 NVS（普通单条增删改使用）。 */
static esp_err_t persist_events(void)
{
    return persist_events_ex(s_events, s_count, s_next_id, false);
}

/**
 * @brief 从 NVS 读取日程数组到 s_events / s_count。
 *
 * @param[in]  h       已打开的 NVS 句柄
 * @param[out] has_key NVS 里是否存在 "events" 键（用于判断是否全新 NVS）
 * @return ESP_OK 正常（含"键不存在"）；ESP_ERR_INVALID_SIZE 表示数据损坏，
 *         调用方应删除该键并重建。
 */
static esp_err_t load_events(nvs_handle_t h, bool *has_key)
{
    *has_key = false;

    size_t len = 0;
    esp_err_t err = nvs_get_blob(h, NVS_KEY_EVENTS, NULL, &len);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;                  /* 全新 NVS，没有任何日程 */
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "读取 events 长度失败: %s", esp_err_to_name(err));
        return err;
    }
    *has_key = true;

    const size_t unit = sizeof(sched_event_t);
    if (len == 0 || (len % unit) != 0 || (len / unit) > SCHED_MAX_EVENTS) {
        ESP_LOGW(TAG, "events blob 长度异常（%u 字节，单条 %u 字节），丢弃并重新初始化",
                 (unsigned)len, (unsigned)unit);
        return ESP_ERR_INVALID_SIZE;
    }

    /* s_events 的容量是 SCHED_MAX_EVENTS 条，上面已经确认不会超，所以不会溢出 */
    size_t want = len;
    err = nvs_get_blob(h, NVS_KEY_EVENTS, s_events, &want);
    if (err != ESP_OK || want != len) {
        ESP_LOGW(TAG, "读取 events 失败: %s（读到 %u/%u 字节）",
                 esp_err_to_name(err), (unsigned)want, (unsigned)len);
        return ESP_ERR_INVALID_SIZE;
    }
    s_count = (uint8_t)(len / unit);
    return ESP_OK;
}

/** @brief 逐条校验刚加载的数据，丢掉损坏条目（例如字段被写满、没有结尾 '\0'）。 */
static void drop_invalid_entries(void)
{
    uint8_t w = 0;

    for (uint8_t i = 0; i < s_count; i++) {
        sched_event_t *e = &s_events[i];

        /* 先在各字段最后一字节强制补 '\0'，保证后面所有字符串操作都安全 */
        e->date[SCHED_DATE_LEN - 1]         = '\0';
        e->start[SCHED_TIME_LEN - 1]        = '\0';
        e->end[SCHED_TIME_LEN - 1]          = '\0';
        e->title[SCHED_TITLE_LEN - 1]       = '\0';
        e->location[SCHED_LOCATION_LEN - 1] = '\0';

        if (e->id == 0 || !date_is_valid(e->date) || !time_is_valid(e->start) ||
            !time_is_valid(e->end) || e->title[0] == '\0') {
            ESP_LOGW(TAG, "丢弃损坏的日程条目（原位置 #%u）", (unsigned)i);
            continue;
        }
        if (w != i) {
            s_events[w] = *e;
        }
        w++;
    }

    if (w != s_count) {
        memset(&s_events[w], 0, (size_t)(s_count - w) * sizeof(sched_event_t));
    }
    s_count = w;
}

/* ==========================================================================
 * 旧分区一次性迁移（内部函数，要求已持锁）
 *
 * 规则很简单，但每一条都是为了"绝不丢板上已有的 194 条日程"：
 *   · 只有 sched2 里**既没有** "events" 键、也没有 "seeded" 标记时才尝试迁移
 *     （标记是为了真正的"一次性"：用户清空全部日程后 events 键会消失，
 *      不能因此下次启动又把旧分区的 194 条搬回来）；
 *   · 旧分区用 NVS_READONLY 打开，任何失败分支都不擦除、不写入旧分区；
 *   · 迁移是"读进 s_events → persist_events_ex 一次 commit 写 sched2"；
 *   · 写失败时旧分区原封不动，内存里先留着这份数据让界面可用，下次启动再试。
 * ========================================================================== */
static bool migrate_from_legacy_partition(void)
{
    esp_err_t err = nvs_flash_init_partition(NVS_PARTITION_LEGACY);
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* ★ 绝对不能走主分区的"擦除后重建"分支：那会把旧日程整个抹掉。 */
        ESP_LOGW(TAG, "旧分区 \"%s\" 需要重新初始化（%s），为保护旧数据跳过迁移",
                 NVS_PARTITION_LEGACY, esp_err_to_name(err));
        return false;
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "旧分区 \"%s\" 不可用: %s（跳过迁移）",
                 NVS_PARTITION_LEGACY, esp_err_to_name(err));
        return false;
    }

    nvs_handle_t h = 0;
    err = nvs_open_from_partition(NVS_PARTITION_LEGACY, NVS_NAMESPACE,
                                  NVS_READONLY, &h);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return false;                   /* 旧分区里没有这个命名空间：没东西可迁移 */
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "打开旧分区命名空间 \"%s\" 失败: %s（跳过迁移）",
                 NVS_NAMESPACE, esp_err_to_name(err));
        return false;
    }

    bool has_key = false;
    err = load_events(h, &has_key);
    if (err != ESP_OK) {
        /* 长度异常/读失败：旧数据保持原样，本次当没有数据 */
        ESP_LOGW(TAG, "读取旧分区 events 失败: %s（跳过迁移，不修改旧分区）",
                 esp_err_to_name(err));
        nvs_close(h);
        memset(s_events, 0, sizeof(s_events));
        s_count = 0;
        return false;
    }

    uint16_t nid = 0;
    const bool has_next_id = (nvs_get_u16(h, NVS_KEY_NEXT_ID, &nid) == ESP_OK) && (nid != 0);
    uint8_t seeded = 0;
    const bool has_seeded = (nvs_get_u8(h, NVS_KEY_SEEDED, &seeded) == ESP_OK) && (seeded != 0);
    nvs_close(h);

    if (!has_key) {
        s_count = 0;
        /* 旧分区被用户清空过（没有 events 键，但 seeded=1）：只把"已灌过"这个
         * 标记搬到 sched2，否则本次启动会又灌一遍内置课表。 */
        if (has_seeded) {
            if (persist_events_ex(NULL, 0, 1, true) == ESP_OK) {
                s_seeded = true;
                ESP_LOGI(TAG, "旧 sched 分区已被清空，仅迁移 seeded 标记到 sched2");
            } else {
                ESP_LOGW(TAG, "迁移 seeded 标记到 sched2 失败，本次启动跳过课表导入");
                s_seeded = true;        /* 至少本次不要重新灌课表 */
            }
        }
        return false;                   /* 没有 events：按"空库"处理 */
    }

    const uint8_t legacy_count = s_count;
    drop_invalid_entries();
    if (s_count == 0) {
        ESP_LOGW(TAG, "旧分区 %u 条日程全部无效，跳过迁移", (unsigned)legacy_count);
        return false;
    }

    /* next_id 与 seeded 也一起搬过去，保证导入客户端拿到的 id 不重号 */
    uint16_t next_id = has_next_id ? nid : 0;
    const uint16_t mx = max_id();
    if (next_id == 0 || next_id <= mx) {
        next_id = (uint16_t)(mx + 1);
        if (next_id == 0) {
            next_id = 1;
        }
    }
    s_next_id = next_id;
    s_seeded  = true;                   /* 迁移完成标记：以后 events 键被删也不再迁回 */

    /* 必须 mark_seeded=true：seeded 就是"这个分区已经初始化过"的标记。
     * 若沿用旧分区的 seeded=0，用户清空全部日程后下次启动会再次触发迁移。 */
    err = persist_events_ex(s_events, s_count, next_id, true);
    if (err != ESP_OK) {
        /* 写 sched2 失败：旧分区一个字节都没动。内存里保留这份数据，
         * 让本次开机仍能看到日程；下次启动 sched2 仍然没有 events 键，
         * 会自动再试一次迁移。 */
        ESP_LOGW(TAG, "从旧 sched 分区迁移 %u 条日程到 sched2 失败: %s"
                      "（旧分区数据未改动，下次启动重试）",
                 (unsigned)s_count, esp_err_to_name(err));
        return false;
    }

    ESP_LOGI(TAG, "从旧 sched 分区迁移 %u 条日程到 sched2（旧分区数据保留，不删除）",
             (unsigned)s_count);
    return true;
}

/* ==========================================================================
 * 课表导入（内部函数，要求已持锁）
 *
 * 数据来自 components/app_core/course_table.c —— 由
 * tools/ics_to_schedule.py 从 .ics 课表展开而来（RRULE 已在电脑上展开）。
 *
 * 为什么不在设备上解析 .ics：
 *   · RRULE（每周重复 + UNTIL）展开要算日期、还要处理 UTC/本地时差；
 *   · SD 卡目前只保存 ICS 原文件，设备端尚没有 RRULE 解析器；
 *   · 展开结果对一学期是固定的，没必要每次开机重算。
 * 所以选择"电脑上展开 → 生成 C 数组 → 首次启动灌进 NVS"。
 * ========================================================================== */
static int seed_courses_locked(void)
{
    if (g_course_table_len == 0) {
        ESP_LOGW(TAG, "课表为空（course_table.c 未生成？）");
        return -1;
    }

    const uint8_t old_count = s_count;
    const uint16_t old_next_id = s_next_id;
    int added = 0;
    for (uint16_t i = 0; i < g_course_table_len; i++) {
        if (s_count >= SCHED_MAX_EVENTS) {
            ESP_LOGW(TAG, "日程容量已满 (%d)，课表剩余 %u 条未导入",
                     SCHED_MAX_EVENTS, (unsigned)(g_course_table_len - i));
            break;
        }
        sched_event_t clean;
        if (!event_sanitize(&g_course_table[i], &clean)) {
            continue;
        }
        clean.id = id_alloc();
        if (clean.id == 0) {
            break;
        }
        s_events[s_count] = clean;
        s_count++;
        added++;
    }

    if (added > 0) {
        const esp_err_t err = persist_events_ex(s_events, s_count, s_next_id, true);
        if (err != ESP_OK) {
            /* 写 NVS 失败则回滚内存状态，保证 RAM 与 Flash 一致 */
            memset(&s_events[old_count], 0, (size_t)(s_count - old_count) * sizeof(sched_event_t));
            s_count = old_count;
            s_next_id = old_next_id;
            ESP_LOGW(TAG, "课表写入 NVS 失败: %s", esp_err_to_name(err));
            return -1;
        }
        s_seeded = true;
    }
    return added;
}

/* ==========================================================================
 * 初始化
 * ========================================================================== */
esp_err_t scheduler_init(void)
{
    if (s_ready) {
        return ESP_OK;                  /* 重复初始化直接放行 */
    }

    if (s_mux == NULL) {
        s_mux = xSemaphoreCreateRecursiveMutex();
        ESP_RETURN_ON_FALSE(s_mux != NULL, ESP_ERR_NO_MEM, TAG, "创建互斥锁失败");
    }
    if (!lock(SCHED_LOCK_TIMEOUT_MS)) {
        ESP_LOGE(TAG, "初始化加锁超时");
        return ESP_ERR_TIMEOUT;
    }

    memset(s_events, 0, sizeof(s_events));
    s_count   = 0;
    s_next_id = 1;
    s_seeded  = false;

    /* 课表用独立的 nvs 型分区（见文件头 NVS_PARTITION 的说明）。
     * nvs_flash_init_partition() 对同一个分区重复调用是安全的，
     * 但**第一次**必须由我们来做，否则该分区的 NVS 没有初始化。 */
    esp_err_t err = nvs_flash_init_partition(NVS_PARTITION);
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "分区 \"%s\" 需要重新初始化（%s），执行擦除",
                 NVS_PARTITION, esp_err_to_name(err));
        const esp_err_t erase_err = nvs_flash_erase_partition(NVS_PARTITION);
        if (erase_err == ESP_OK) {
            err = nvs_flash_init_partition(NVS_PARTITION);
        } else {
            ESP_LOGE(TAG, "擦除分区 \"%s\" 失败: %s",
                     NVS_PARTITION, esp_err_to_name(erase_err));
            err = erase_err;
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "分区 \"%s\" 初始化失败: %s（partitions.csv 里有这个分区吗？）",
                 NVS_PARTITION, esp_err_to_name(err));
        unlock();
        return err;
    }

    nvs_handle_t h = 0;
    err = nvs_open_from_partition(NVS_PARTITION, NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "打开命名空间 \"%s\" 失败: %s", NVS_NAMESPACE, esp_err_to_name(err));
        unlock();
        return err;
    }

    bool has_key = false;
    err = load_events(h, &has_key);
    if (err == ESP_ERR_INVALID_SIZE) {
        /* 数据损坏 / 长度不是结构体整数倍：删掉重建 */
        const esp_err_t erase_err = nvs_erase_key(h, NVS_KEY_EVENTS);
        if (erase_err != ESP_OK && erase_err != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "删除损坏的 events 键失败: %s", esp_err_to_name(erase_err));
        }
        nvs_commit(h);
        memset(s_events, 0, sizeof(s_events));
        s_count  = 0;
        has_key  = false;
        err      = ESP_OK;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "加载日程失败: %s", esp_err_to_name(err));
        nvs_close(h);
        unlock();
        return err;
    }
    drop_invalid_entries();

    uint16_t nid = 0;
    const bool has_next_id = (nvs_get_u16(h, NVS_KEY_NEXT_ID, &nid) == ESP_OK) && (nid != 0);

    uint8_t seeded = 0;
    const bool has_seeded = (nvs_get_u8(h, NVS_KEY_SEEDED, &seeded) == ESP_OK) && (seeded != 0);

    nvs_close(h);

    s_seeded = has_seeded;

    /* next_id：优先用存档值；存档丢了就取"已有最大 id + 1"，并保证不冲突 */
    const uint16_t mx = max_id();
    if (has_next_id) {
        s_next_id = nid;
    }
    if (!has_next_id || s_next_id <= mx) {
        s_next_id = (uint16_t)(mx + 1);
        if (s_next_id == 0) {
            s_next_id = 1;
        }
    }

    /* ★ sched2 是全新分区（没有 events 键、也没有 seeded 标记）时，
     *   从旧 "sched" 分区一次性迁移。只在此时读旧分区；迁移成功后旧分区
     *   就再也不参与任何读写。旧分区没有数据（或读/写失败）时保持
     *   has_key=false，走下面的空库/seed 流程。
     *   注意也要检查 has_seeded：用户清空全部日程后 sched2 的 events 键会
     *   消失，但 seeded 标记还在，不能因此把旧分区的日程又迁回来。 */
    if (!has_key && !has_seeded) {
        if (migrate_from_legacy_partition()) {
            has_key = true;
        }
    }

    ESP_LOGI(TAG, "日程加载完成：%u 条，next_id=%u", (unsigned)s_count, (unsigned)s_next_id);

    /* 全新 NVS（没有 events 键）且从未灌过时，把内置课表写进去，保证首屏不空。
     * 只做一次：之后用户自己增删的日程不会被覆盖（s_seeded 已置位）。 */
    if (!has_key && s_count == 0 && !s_seeded) {
        const int n = seed_courses_locked();
        if (n > 0) {
            ESP_LOGI(TAG, "已导入课表 %d 条", n);
        }
    }

#ifdef CONFIG_APP_SCHED_REIMPORT
    /* 换课表用：CONFIG_APP_SCHED_REIMPORT 打开时，清掉旧日程重新灌一次。
     * 这是显式开关而不是"自动覆盖"，因为静默覆盖用户手工加的日程更糟。
     * 灌完请把该开关关掉，否则每次开机都会清空重灌。 */
    {
        ESP_LOGW(TAG, "APP_SCHED_REIMPORT 已开启：清空旧日程并重新导入课表");
        /* ★ 必须**先把 NVS 里的旧 blob 删掉**，否则新旧两份同时在 NVS 里：
         *   实测旧课表 542 entry + 新课表 534 entry > 882 entry 总量，
         *   nvs_set_blob 直接报 ESP_ERR_NVS_NOT_ENOUGH_SPACE。
         *   只把内存里的 s_count 清零是不够的 —— NVS 里的数据还在。 */
        s_count = 0;
        s_next_id = 1;
        const esp_err_t derr = persist_events();   /* 此刻 s_count==0 ⇒ 删除该键 */
        if (derr != ESP_OK) {
            ESP_LOGW(TAG, "删除旧日程失败: %s", esp_err_to_name(derr));
        }
        const int n = seed_courses_locked();
        ESP_LOGW(TAG, "重新导入完成：%d 条（请把 APP_SCHED_REIMPORT 关掉再编译）", n);
    }
#endif

    s_ready = true;
    unlock();
    return ESP_OK;
}

int scheduler_seed_courses(void)
{
    if (!s_ready) {
        return -1;
    }
    if (!lock(SCHED_LOCK_TIMEOUT_MS)) {
        return -1;
    }
    if (s_seeded) {
        unlock();
        return 0;
    }
    const int n = seed_courses_locked();
    unlock();
    return n;
}

/* ==========================================================================
 * 增 / 改 / 删
 * ========================================================================== */
esp_err_t scheduler_upsert(sched_event_t *ev)
{
    if (ev == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }

    sched_event_t clean;
    if (!event_sanitize(ev, &clean)) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!lock(SCHED_LOCK_TIMEOUT_MS)) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = ESP_OK;

    if (ev->id == 0) {
        /* --- 新增 --- */
        if (s_count >= SCHED_MAX_EVENTS) {
            err = ESP_ERR_NO_MEM;
        } else {
            const uint16_t id = id_alloc();
            if (id == 0) {
                err = ESP_FAIL;
            } else {
                clean.id = id;
                s_events[s_count] = clean;
                s_count++;

                err = persist_events();
                if (err != ESP_OK) {
                    /* 回滚：内存必须和 Flash 保持一致 */
                    s_count--;
                    memset(&s_events[s_count], 0, sizeof(sched_event_t));
                } else {
                    *ev = clean;        /* 回填：自动分配的 id + 截断后的字段 */
                    ESP_LOGI(TAG, "新增日程 #%u [%s %s] %s",
                             (unsigned)id, clean.date, clean.start, clean.title);
                }
            }
        }
    } else {
        /* --- 更新 --- */
        const int idx = find_index(ev->id);
        if (idx < 0) {
            err = ESP_ERR_NOT_FOUND;
        } else {
            const sched_event_t old = s_events[idx];
            clean.id = ev->id;
            s_events[idx] = clean;

            err = persist_events();
            if (err != ESP_OK) {
                s_events[idx] = old;    /* 回滚 */
            } else {
                *ev = clean;            /* 回填规范化后的内容 */
                ESP_LOGI(TAG, "更新日程 #%u [%s %s] %s",
                         (unsigned)clean.id, clean.date, clean.start, clean.title);
            }
        }
    }

    unlock();

    if (err == ESP_ERR_NO_MEM) {
        ESP_LOGW(TAG, "日程已满（最多 %d 条），新增失败", SCHED_MAX_EVENTS);
    } else if (err == ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "要更新的日程 #%u 不存在", (unsigned)ev->id);
    }
    return err;
}

esp_err_t scheduler_remove(uint16_t id)
{
    if (id == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!lock(SCHED_LOCK_TIMEOUT_MS)) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t err = ESP_OK;
    const int idx = find_index(id);

    if (idx < 0) {
        err = ESP_ERR_NOT_FOUND;
    } else {
        const sched_event_t removed = s_events[idx];

        for (uint8_t i = (uint8_t)idx; (i + 1) < s_count; i++) {
            s_events[i] = s_events[i + 1];
        }
        s_count--;
        memset(&s_events[s_count], 0, sizeof(sched_event_t));

        err = persist_events();
        if (err != ESP_OK) {
            /* 回滚：整体右移一位，把被删的条目放回原位 */
            for (uint8_t i = s_count; i > (uint8_t)idx; i--) {
                s_events[i] = s_events[i - 1];
            }
            s_events[idx] = removed;
            s_count++;
            ESP_LOGW(TAG, "删除 #%u 写 NVS 失败，已回滚", (unsigned)id);
        } else {
            ESP_LOGI(TAG, "已删除日程 #%u", (unsigned)id);
        }
    }

    unlock();
    return err;
}

esp_err_t scheduler_replace_all(const sched_event_t *items, size_t count,
                                size_t *out_written, size_t *out_bad_index)
{
    if (out_written != NULL) {
        *out_written = 0;
    }
    if (out_bad_index != NULL) {
        *out_bad_index = (size_t)-1;
    }
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (count > SCHED_MAX_EVENTS) {
        if (out_bad_index != NULL) {
            *out_bad_index = SCHED_MAX_EVENTS;
        }
        return ESP_ERR_INVALID_SIZE;
    }
    if (count > 0 && items == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    /* 先在工作区完成校验、规范化、id 去重/分配；此时 s_events 完全没动。 */
    sched_event_t *work = NULL;
    if (count > 0) {
        const size_t bytes = count * sizeof(sched_event_t);
        work = heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (work == NULL) {
            work = heap_caps_malloc(bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
        if (work == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    size_t used = 0;
    for (size_t i = 0; i < count; i++) {
        sched_event_t clean;
        if (!event_sanitize(&items[i], &clean)) {
            if (out_bad_index != NULL) {
                *out_bad_index = i;
            }
            free(work);
            return ESP_ERR_INVALID_ARG;
        }

        /* 输入带 id 时保留 id 并允许“后面的同 id 覆盖前面的”，
         * 与单条 scheduler_upsert() 的更新语义一致；id=0 的条目最后统一分配。 */
        const uint16_t wanted = items[i].id;
        if (wanted != 0) {
            const int idx = find_index_in(work, used, wanted);
            if (idx >= 0) {
                clean.id = wanted;
                work[idx] = clean;
                continue;
            }
            clean.id = wanted;
        }
        work[used++] = clean;
    }

    for (size_t i = 0; i < used; i++) {
        if (work[i].id != 0) {
            continue;
        }
        uint16_t candidate = 1;
        while (id_in_array(work, used, candidate)) {
            candidate++;
            if (candidate == 0) {
                candidate = 1;
            }
        }
        work[i].id = candidate;
    }

    uint16_t maxid = 0;
    for (size_t i = 0; i < used; i++) {
        if (work[i].id > maxid) {
            maxid = work[i].id;
        }
    }
    uint16_t next_id = (uint16_t)(maxid + 1);
    if (next_id == 0) {
        next_id = 1;
    }

    if (!lock(SCHED_LOCK_TIMEOUT_MS)) {
        free(work);
        return ESP_ERR_TIMEOUT;
    }

    /* 只有 NVS 写成功后才替换内存；失败时 s_events 仍是旧数据。 */
    const esp_err_t err = persist_events_ex(work, used, next_id, true);
    if (err == ESP_OK) {
        memset(s_events, 0, sizeof(s_events));
        if (used > 0) {
            memcpy(s_events, work, used * sizeof(sched_event_t));
        }
        s_count = (uint8_t)used;
        s_next_id = next_id;
        s_seeded = true;            /* 用户主动替换/清空，重启后不再灌演示数据 */
    }
    unlock();
    free(work);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "批量替换日程失败: %s（旧数据保持不变）", esp_err_to_name(err));
        return err;
    }

    if (out_written != NULL) {
        *out_written = used;
    }
    ESP_LOGI(TAG, "批量替换日程成功: 输入 %u 条，写入 %u 条",
             (unsigned)count, (unsigned)used);
    return ESP_OK;
}

esp_err_t scheduler_clear_all(void)
{
    return scheduler_replace_all(NULL, 0, NULL, NULL);
}

/* ==========================================================================
 * 查询
 * ========================================================================== */
esp_err_t scheduler_list_all(sched_event_t *out, uint8_t out_capacity, uint8_t *out_count)
{
    if (out_count == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (out == NULL && out_capacity != 0) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_count = 0;

    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!lock(SCHED_LOCK_TIMEOUT_MS)) {
        return ESP_ERR_TIMEOUT;
    }

    const uint8_t n = (s_count < out_capacity) ? s_count : out_capacity;
    if (n > 0) {
        memcpy(out, s_events, (size_t)n * sizeof(sched_event_t));
    }
    *out_count = n;

    unlock();
    return ESP_OK;
}

esp_err_t scheduler_get_day(const char *date, sched_day_t *out)
{
    if (date == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));       /* 出错时也给调用方一个干净的输出 */
    if (!date_is_valid(date)) {
        ESP_LOGW(TAG, "查询日期非法: \"%.10s\"（应为 YYYY-MM-DD）", date);
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!lock(SCHED_LOCK_TIMEOUT_MS)) {
        return ESP_ERR_TIMEOUT;
    }

    copy_str(out->date, sizeof(out->date), date);

    uint8_t found = 0;
    uint8_t kept  = 0;

    for (uint8_t i = 0; i < s_count; i++) {
        if (strcmp(s_events[i].date, date) != 0) {
            continue;
        }
        found++;
        if (kept < SCHED_MAX_PER_DAY) {
            insert_sorted(out->items, kept, &s_events[i]);
            kept++;
        } else if (event_before(&s_events[i], &out->items[SCHED_MAX_PER_DAY - 1])) {
            /* 单日超过上限时淘汰最晚的条目，避免把更早或全天事件丢弃 */
            insert_sorted(out->items, SCHED_MAX_PER_DAY - 1, &s_events[i]);
        }
    }
    out->count = kept;

    unlock();

    if (found > SCHED_MAX_PER_DAY) {
        ESP_LOGW(TAG, "%s 当天有 %u 条日程，只返回前 %d 条",
                 date, (unsigned)found, SCHED_MAX_PER_DAY);
    }
    return ESP_OK;
}

/** @brief 取相对今天的第 days 天（0=今天，1=明天）的日程。 */
static esp_err_t get_day_offset(int days, sched_day_t *out)
{
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    const time_t now = time(NULL);
    if (now < (time_t)SCHED_TIME_MIN_VALID) {
        ESP_LOGW(TAG, "系统时间未同步，无法查询今天/明天");
        return ESP_ERR_INVALID_STATE;
    }

    struct tm tmv;
    localtime_r(&now, &tmv);
    tmv.tm_mday += days;
    mktime(&tmv);                       /* 归一化，自动进位到月/年 */

    char buf[SCHED_DATE_LEN] = { 0 };
    if (strftime(buf, sizeof(buf), "%Y-%m-%d", &tmv) == 0) {
        ESP_LOGE(TAG, "格式化日期失败");
        return ESP_FAIL;
    }
    return scheduler_get_day(buf, out);
}

esp_err_t scheduler_get_today(sched_day_t *out)
{
    return get_day_offset(0, out);
}

esp_err_t scheduler_get_tomorrow(sched_day_t *out)
{
    return get_day_offset(1, out);
}

uint8_t scheduler_count(void)
{
    if (!s_ready) {
        return 0;
    }
    if (!lock(SCHED_LOCK_TIMEOUT_MS)) {
        return 0;
    }

    const uint8_t n = s_count;

    unlock();
    return n;
}

/* ==========================================================================
 * 清理
 * ========================================================================== */
int scheduler_purge_old(const char *today_ymd, int keep_days)
{
    int y0 = 0;
    int m0 = 0;
    int d0 = 0;

    if (!date_parse(today_ymd, &y0, &m0, &d0)) {
        ESP_LOGW(TAG, "清理日程：today_ymd 非法");
        return -1;
    }
    if (keep_days < 0) {
        keep_days = 0;
    }
    if (!s_ready) {
        return -1;
    }
    if (!lock(SCHED_LOCK_TIMEOUT_MS)) {
        return -1;
    }

    /* 保留天数 >= limit 的日程，更早的删掉 */
    const int32_t limit = date_to_days(y0, m0, d0) - (int32_t)keep_days;

    sched_event_t *work = (sched_event_t *)calloc(SCHED_MAX_EVENTS, sizeof(sched_event_t));
    if (work == NULL) {
        unlock();
        return 0;
    }

    uint8_t w = 0;
    int removed = 0;

    for (uint8_t i = 0; i < s_count; i++) {
        int ey = 0;
        int em = 0;
        int ed = 0;
        bool drop = false;

        if (date_parse(s_events[i].date, &ey, &em, &ed)) {
            drop = date_to_days(ey, em, ed) < limit;
        }
        if (drop) {
            removed++;
            continue;
        }
        work[w++] = s_events[i];
    }

    if (removed > 0) {
        const esp_err_t err = persist_events_ex(work, w, s_next_id, false);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "清理 %d 条旧日程后写 NVS 失败: %s（保持内存不变）",
                     removed, esp_err_to_name(err));
            removed = 0;
        } else {
            memset(s_events, 0, sizeof(s_events));
            if (w > 0) {
                memcpy(s_events, work, (size_t)w * sizeof(sched_event_t));
            }
            s_count = w;
            ESP_LOGI(TAG, "已清理 %d 条过期日程（基准 %s，保留最近 %d 天）",
                     removed, today_ymd, keep_days);
        }
    }

    free(work);
    unlock();
    return removed;
}

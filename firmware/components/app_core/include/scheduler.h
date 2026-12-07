/**
 * @file scheduler.h
 * @brief 日程存储与查询：NVS 持久化 + 静态内存缓存。
 *
 * 设计要点：
 *   · 全部日程存在一个 NVS blob 里（分区 "sched2"，命名空间 "sched"，键 "events"），
 *     开机一次性读进静态数组，之后所有查询都只走内存，不碰 Flash。
 *   · 任何写操作（增 / 改 / 删 / 清空）都会立刻把整个数组写回 NVS 并 commit，
 *     掉电不丢数据；写失败时会把内存改动回滚，保证内存与 Flash 一致。
 *   · 用递归互斥锁保护"内存缓存 + NVS 写"，所以可以在持锁期间安全地调用内部函数。
 *   · 本模块刻意不依赖 app_state / bsp：只依赖 ESP-IDF 系统组件，
 *     这样它可以被 UI、BLE 配网、串口调试等任何模块复用。
 *
 * 线程约定：
 *   · 所有接口内部自己加锁，调用方不需要（也不应该）持锁。
 *   · 结构体按值传递 / 返回，不返回内部指针，避免跨线程生命周期问题。
 *
 * 容量：sizeof(sched_event_t) ≈ 100 字节。
 *
 *   ★ SCHED_MAX_EVENTS = 200 是**为导入课表特意放大**的：
 *     一学期的课表（38 条 RRULE）展开后是 194 场，
 *     原来的 48 条根本装不下 —— 那会让导入"成功"但只进去前 48 条，
 *     而且不会有任何报错，最难查。
 *     代价：内存缓存 20KB（静态 .bss）+ NVS blob 约 20KB，
 *     对 8MB PSRAM / 512KB 内部 RAM 的板子无压力。
 *     blob 本身不会进入 .rodata，所以不影响 Flash。
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SCHED_MAX_EVENTS        200     /* 全局最多保存多少条（放得下一学期课表） */
#define SCHED_MAX_PER_DAY       8       /* 单日最多返回多少条 */
#define SCHED_TITLE_LEN         40
#define SCHED_LOCATION_LEN      20
#define SCHED_DATE_LEN          12      /* "2026-10-14" + NUL */
#define SCHED_TIME_LEN          6       /* "09:30" + NUL */

/** 单条日程 */
typedef struct {
    uint16_t id;                                  /* 唯一 id，0 表示无效 */
    char     date[SCHED_DATE_LEN];                /* 开始日期 YYYY-MM-DD */
    char     start[SCHED_TIME_LEN];               /* 开始时间 HH:MM */
    char     end[SCHED_TIME_LEN];                 /* 结束时间 HH:MM，可为空串表示未指定 */
    char     title[SCHED_TITLE_LEN];              /* 标题，UTF-8，可能含中文 */
    char     location[SCHED_LOCATION_LEN];        /* 地点，可为空串 */
    uint8_t  remind_min;                          /* 提前多少分钟提醒，0=不提醒 */
    bool     all_day;                             /* 全天事件 */
} sched_event_t;

/** 查询结果 */
typedef struct {
    sched_event_t items[SCHED_MAX_PER_DAY];
    uint8_t       count;
    char          date[SCHED_DATE_LEN];           /* 实际查询的日期 */
} sched_day_t;

/** 初始化：打开 NVS 分区 "sched2" 的命名空间 "sched"，加载全部日程到内存。
 *
 *  重复调用是安全的（第二次直接返回 ESP_OK）。
 *  本模块只调用 nvs_flash_init_partition("sched2")，**不会**初始化默认 nvs 分区。
 *  默认分区的初始化由 app_main 在 net_config_load() 之前完成。
 *
 *  ★ 分区迁移：旧固件把日程存在 32KB 的 "sched" 分区。partition 表里 "sched"
 *  原样保留（不改偏移、不删除），首次启动若 "sched2" 里既没有 "events" 键、
 *  也没有 "seeded" 标记，会把旧分区的 events/next_id 一次性复制到 "sched2"
 *  并在同一个 commit 里写入 seeded 标记。这样即使用户清空全部日程（events
 *  键消失），下次启动也不会把旧分区的数据再迁回来。
 *  迁移只读旧分区；写失败时只打 ESP_LOGW，旧分区数据保持原样，下次启动重试。
 *  若旧分区只剩 "seeded" 标记（用户清空过日程），只把标记搬过去，不再灌课表。
 *
 *  @return ESP_OK / ESP_ERR_NO_MEM / ESP_ERR_TIMEOUT / NVS 相关错误码
 */
esp_err_t scheduler_init(void);

/** 新增/更新一条日程。id==0 表示新增（自动分配 id），否则更新同 id 的条目。
 *  写入成功后立即持久化到 NVS。
 *
 *  字符串字段最多取 (字段长度-1) 字节并强制补 '\0'，所以传长字符串只会被截断，
 *  不会越界。校验不通过返回 ESP_ERR_INVALID_ARG；id 不存在返回 ESP_ERR_NOT_FOUND；
 *  已存满 SCHED_MAX_EVENTS 条时新增返回 ESP_ERR_NO_MEM。
 *
 *  写入成功后 *ev 会被回填成实际存进去的内容（自动分配的 id、截断后的字符串），
 *  所以调用方拿到的就是"权威版本"。
 */
esp_err_t scheduler_upsert(sched_event_t *ev);   /* ev->id 会被回填 */

/** 删除一条日程。
 *
 *  @return ESP_OK / ESP_ERR_INVALID_ARG(id==0) / ESP_ERR_NOT_FOUND / NVS 错误码
 */
esp_err_t scheduler_remove(uint16_t id);

/** 取全部日程（用于后续"全部列表"界面）。out_capacity 是容量，*out_count 返回实际条数。
 *  超出容量的部分被丢弃；out_capacity 为 0 时 out 可以是 NULL（只取条数）。
 */
esp_err_t scheduler_list_all(sched_event_t *out, uint8_t out_capacity, uint8_t *out_count);

/** 查询某一天（date 形如 "2026-10-14"）的日程，按开始时间升序排列。
 *  all_day 事件排在前面。超出 SCHED_MAX_PER_DAY 的丢弃。
 *
 *  日期格式非法返回 ESP_ERR_INVALID_ARG。
 */
esp_err_t scheduler_get_day(const char *date, sched_day_t *out);

/** 便捷：查询"今天"（用当前系统时间）与"明天"。
 *  系统时间尚未同步（仍是 1970）时返回 ESP_ERR_INVALID_STATE，out 被清零。
 */
esp_err_t scheduler_get_today(sched_day_t *out);
esp_err_t scheduler_get_tomorrow(sched_day_t *out);

/** 从列表里删掉已经过去超过 N 天的日程，返回删除条数。
 *  now_ymd 形如 "2026-10-14"。
 *
 *  规则：日期早于 (today_ymd - keep_days) 的条目被删除；
 *        keep_days = 0 表示只保留今天及以后的日程。
 *
 *  @return 实际删除条数；参数非法或模块未初始化时返回 -1。
 */
int scheduler_purge_old(const char *today_ymd, int keep_days);

/**
 * @brief 原子替换全部日程（网页 replace 导入用）。
 *
 * 先把整个输入数组校验、规范化、按 id 去重（同 id 后者覆盖前者），
 * 再一次性 persist；只有 NVS 成功后才替换内存。
 *
 * - 输入条数 > SCHED_MAX_EVENTS：ESP_ERR_INVALID_SIZE
 * - 任何一条日期/时间/标题非法：ESP_ERR_INVALID_ARG，*out_bad_index 给出下标
 * - 分配/NVS/加锁失败：保留原日程，返回对应错误码
 * - count == 0：允许，等价于清空并把 seeded 置位（一次 commit 完成）
 *
 * @param items          输入数组；count==0 时可为 NULL
 * @param count          输入条数
 * @param out_written    成功时写入条数（去重后）
 * @param out_bad_index  失败时第一条非法输入的下标；成功或非校验错误为 (size_t)-1
 */
esp_err_t scheduler_replace_all(const sched_event_t *items, size_t count,
                                size_t *out_written, size_t *out_bad_index);

/** 清空全部日程（排障用）。
 *  现在走 scheduler_replace_all(NULL, 0)，NVS 写失败时旧日程保持不变。
 */
esp_err_t scheduler_clear_all(void);

/**
 * @brief 首次启动时灌入课表（`g_course_table`，由 tools/ics_to_schedule.py 生成）。
 *
 * 只在**从未灌过**（NVS 键 "seeded" 为 0）时执行一次，之后重启都跳过，
 * 所以用户自己增删的日程不会被覆盖。想重新导入：
 *     idf.py -p COM16 erase-flash 之后重新烧录，或用 scheduler_clear_all() 清空。
 *
 * @return 实际写入的条数；<0 表示失败（模块未初始化 / NVS 错误）
 */
int scheduler_seed_courses(void);

/** @brief 当前已存条数。 */
uint8_t scheduler_count(void);

#ifdef __cplusplus
}
#endif

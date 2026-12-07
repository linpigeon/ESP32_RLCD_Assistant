/**
 * @file ical.h
 * @brief 设备端 .ics 解析器：把 VEVENT（含 RRULE 子集）展开成 sched_event_t。
 *
 * 为什么要在设备上解析：
 *   · 网页只把原始 ICS 存到 SD 卡时，设备上的日程还得靠电脑跑
 *     tools/ics_to_schedule.py 再手动贴 JSON，换一张课表就得开电脑；
 *   · 现在 SD 卡上的 /sdcard/calendar/calendar.ics 本身就是"课表来源"，
 *     点一次网页按钮就能展开 + 原子替换，电脑只负责上传文件。
 *
 * 支持范围（刻意做成子集，语义写死、可预测）：
 *   · 属性：DTSTART / DTEND / DURATION / SUMMARY / LOCATION / RRULE /
 *     EXDATE / UID（UID 只解析，不参与导入）；其余属性忽略；
 *   · 日期时间：YYYYMMDD（VALUE=DATE 全天）、YYYYMMDDTHHMMSS（本地）、
 *     YYYYMMDDTHHMMSSZ（UTC）。UTC 用"当前时区偏移"换算成本地墙钟，
 *     **不处理夏令时**（设备 TZ 固定 CST-8，没有 DST）；TZID= 参数一律
 *     按本地时间处理，不去查时区库；
 *   · RRULE：FREQ=DAILY|WEEKLY|MONTHLY、INTERVAL=1..52、COUNT、UNTIL、
 *     BYDAY（WEEKLY 必用）、BYMONTHDAY（MONTHLY 单值）；WKST 忽略；
 *     其它 FREQ / 参数（BYHOUR、BYSETPOS、BYYEARDAY…）算"不支持"，
 *     整个 VEVENT 跳过并计入 unsupported_rrule。
 *
 * 内存约束（板上内部 RAM 紧张，解析时不能和 LVGL/HTTP 抢堆）：
 *   · 不调用 malloc / calloc / realloc；
 *   · 栈上缓冲每个都小于 1KB；
 *   · 展开结果的容器由调用方提供（out / out_cap），解析器只往里写；
 *   · 每个 VEVENT 的展开迭代有硬上限（20000 次），异常 RRULE 不会卡死。
 *
 * 本模块不可重入：内部状态放在 .bss（只有几字节 × 十来个字段），
 * 目前只由 HTTP 任务同步调用；以后要在多任务里用需要加锁或改成传上下文。
 */

#pragma once

#include <stddef.h>

#include "esp_err.h"
#include "scheduler.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 一次导入的统计（也用于网页上给人看的说明）。 */
typedef struct {
    int parsed_vevents;     /* 读到的 VEVENT 数 */
    int expanded;           /* 窗口内展开出的实例数（截断前） */
    int imported;           /* 实际写入 out 的条数（<= out_cap） */
    int dropped_cap;        /* 因 out_cap 截断丢弃的实例数 */
    int unsupported_rrule;  /* 含不支持 RRULE 而被跳过的 VEVENT 数 */
    int skipped_invalid;    /* 日期/时间非法或超出迭代上限被跳过的实例数 */
    int window_days;
    char window_from[12];   /* "YYYY-MM-DD" */
    char window_to[12];     /* "YYYY-MM-DD" */
} ical_stats_t;

/* 解析 path 指向的 .ics，把展开结果写入 out（最多 out_cap 条，按日期+开始时间升序）。
 * 窗口：今天 00:00 起 window_days 天（含当天）。
 * 返回：ESP_OK；ESP_ERR_NOT_FOUND 文件不存在或没有可导入的 VEVENT；
 *       ESP_ERR_INVALID_ARG 参数非法/系统时间未同步（年份 < 2024）；
 *       ESP_ERR_INVALID_SIZE 文件 > 4MB 或 out_cap==0。
 *
 * 其它 IO 错误返回 ESP_FAIL（调用方按"未修改日程"处理）。
 * out 里的条目 id 一律为 0，由 scheduler_replace_all() 分配。
 */
esp_err_t ical_import_file(const char *path, int window_days,
                           sched_event_t *out, size_t out_cap, ical_stats_t *st);

#ifdef __cplusplus
}
#endif

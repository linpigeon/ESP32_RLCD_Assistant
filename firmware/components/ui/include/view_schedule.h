/**
 * @file view_schedule.h
 * @brief 右栏：日日程视图（周条 + 节日横幅 + 时间轴卡片 + 按键提示）。
 *
 * 布局（面板 132x284，2026-10 改版，按手机日历的日程页重排）：
 *
 *   +--------------------+  y=0
 *   | 今日日程     10月16日 |  16px + 11px
 *   | 周五 · 农历九月初七   |  11px（农历/节日）
 *   |--------------------|  y=33
 *   | 一 二 三 四 五 六 日 |  周条（周一起，11px）
 *   | 12 13 14 15[16]17 18|  14px，目标日黑底白字，有课的日子加小黑点
 *   |--------------------|  y=68
 *   | 重阳节       2天后   |  节日/全天横幅（可选，h=24）
 *   | 14:00 .  形势与政策Ⅲ |  卡片 h=38：左边起止时间，
 *   |   |     明德楼B107  |  右边标题 + 地点
 *   | 15:40 .            |
 *   | ...                |
 *   |--------------------|  y=265
 *   |  KEY 明日 · 双击刷新  |  提示带 18px
 *   +--------------------+  y=284
 *
 * 为什么不是月历：132px 宽的 7x3 数字网格看不出"哪几天有课"，
 * 换成 7 列周条后每个日期都能带一个小黑点，还省下 14px 给卡片。
 * 卡片数按可用高度自动算（无横幅 4 张，有节日横幅 3 张），
 * 条目更多时提示带显示「还有N项」。
 */

#pragma once

#include "app_state.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 创建视图（parent 应为右栏的卡片容器）。 */
void view_schedule_create(lv_obj_t *parent);

/** 按快照刷新内容（内部按 sched_day_offset 查对应那天的课表）。 */
void view_schedule_update(const app_snapshot_t *snap, bool force);

/**
 * @brief 请求下一帧重新从 scheduler 读一遍目标日的日程。
 *
 * 网页导入/删除日程后调用。只置一个 volatile 标志，真正的读取发生在
 * UI 的 1Hz 刷新里（那时才持有 LVGL 锁），所以可以在任意任务里调用。
 */
void view_schedule_mark_dirty(void);

/** @brief 列表上下滚动 delta 张卡（KEY 双击 +1 / BOOT 双击 -1）。 */
void view_schedule_scroll(int delta);

/** 右栏三种模式：0=今日日程课表，1=UniversityToDo 云端待办，2=整月日历。 */
typedef enum {
    SCHED_VIEW_AGENDA = 0,
    SCHED_VIEW_TODO   = 1,
    SCHED_VIEW_MONTH  = 2,
} sched_view_mode_t;

/** @brief 轮换右栏视图：日程 → 云端待办 → 整月日历 → 日程（BOOT 长按）。 */
void view_schedule_calendar_toggle(void);

/** @brief 直接切换右栏视图模式（供语音指令 / Web API 调用）。 */
void view_schedule_set_mode(sched_view_mode_t mode);

/** @brief 查询当前右栏视图模式。 */
sched_view_mode_t view_schedule_get_mode(void);

/** @brief 当前日历是否展开（排障/提示带用）。 */
bool view_schedule_is_expanded(void);

#ifdef __cplusplus
}
#endif

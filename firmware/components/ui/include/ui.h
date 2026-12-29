/**
 * @file ui.h
 * @brief 界面层的对外接口。
 *
 * 约定：
 *   · ui_* 的所有实现都在 components/ui 里，且必须在持有 LVGL 锁的情况下调用；
 *   · 后台任务不直接改控件，而是改 app_state，再由 UI 的刷新任务统一拉取更新。
 */

#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 构建整个界面（三栏骨架 + 首屏静态文字）。
 *
 * 调用者必须已经 bsp_lvgl_lock()。初始化完成后，界面会以约 1Hz 的节奏
 * 自行从 app_state 拉数据刷新，无需外部驱动。
 */
esp_err_t ui_init(void);

/** 自检结束后先整屏刷白，再显示已创建的主界面。 */
void ui_present_main(void);

/**
 * @brief 请求立刻刷新一次天气。
 *
 * 只是置一个标志位，真正的 HTTP 请求由网络任务执行（见 main.c 的 net_task）。
 *
 * @return true 表示标志位被成功置上
 */
bool ui_request_weather_refresh(void);

/**
 * @brief 是否显示秒（false = 省电模式下不刷秒，只在分钟变化时重绘）。
 *
 * 关掉之后每秒一次的整帧刷新会消失，能省 1~2% 的 CPU 和约 0.5mA 的屏幕能量。
 * 内部会取 LVGL 锁并立即隐藏/显示秒标签；取锁失败时由 1Hz 刷新兜底。
 */
void ui_set_seconds_enabled(bool enabled);

/** @brief 当前是否显示秒（bsp_lvgl 用它决定空闲钳制长短）。 */
bool ui_seconds_enabled(void);

/** @brief 取出并清零「手动刷新」标志。返回 true 表示确实有待处理的请求。 */
bool ui_take_weather_refresh_request(void);

/**
 * @brief 播放一次开机自检动画（时钟 88:88 → 滚动 → 落到真实时间）。
 *
 * 内部自己取 LVGL 锁，可在任意任务里调用；重复调用无副作用
 * （动画已经在跑就忽略）。建议在 RTC 时间载入之后再调用，
 * 否则动画会先落到 00:00、等下一次刷新才跳到真实时间。
 */
void ui_start_boot_anim(void);

/** @brief 日程被外部修改（网页导入等）后调用，让右栏下一帧重读。 */
void ui_schedule_changed(void);

/** @brief 当前右栏相对今天偏移了几天（0=今天，1=明天；用于排障输出）。 */
/** @brief 日程列表滚动一行/一页（KEY 双击 +1、BOOT 双击 -1），内部取 LVGL 锁。 */
void ui_schedule_scroll(int delta);

/** @brief 日历/待办/日程三态切换（BOOT 长按），内部取 LVGL 锁。 */
void ui_schedule_calendar_toggle(void);

/** @brief 直接设置右栏视图模式（0=日程，1=云端待办，2=月历），内部取 LVGL 锁。 */
void ui_schedule_set_mode(int mode);

/** @brief 查询当前右栏视图模式（0=日程，1=云端待办，2=月历）。 */
int ui_schedule_get_mode(void);

/** @brief 供 utodo_client 等模块通知右栏待办/日程有新数据。 */
void ui_schedule_mark_dirty(void);

/** @brief 立刻按当前状态重绘一遍（按键改状态后调用，不用等 1Hz 定时器）。 */
void ui_refresh_now(void);

int ui_current_sched_view(void);

#ifdef __cplusplus
}
#endif

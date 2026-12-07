/**
 * @file view_clock.h
 * @brief 左上区：大时钟 + 当前天气 + 电费 + 今日天气摘要。
 *
 * 布局（面板 232x176，坐标相对面板左上角）：
 *
 *   0        12                        150   232
 *   +------------------------------------------+
 *   |  08:42                       [晴] 18°     |  <- 56px 时钟 + 当前天气
 *   |  2026年10月14日 周三                       |  <- 14px
 *   |  ---------------------------------------- |  <- y=102 分隔线
 *   |   今天   |   明天   |   周四               |  <- 12px 星期
 *   |   [icon] |  [icon]  |  [icon]             |  <- 22x22 图标
 *   |  28°/19° | 26°/18°  | 24°/17°             |  <- 14px 温度
 *   +------------------------------------------+
 *     0        ~75       ~149       232
 */

#pragma once

#include "app_state.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 创建视图（parent 应为左上区的卡片容器）。 */
void view_clock_create(lv_obj_t *parent);

/** 旧电源管理 API：秒显示已永久取消，调用不会改变界面。 */
void view_clock_set_seconds_enabled(bool enabled);
void view_clock_apply_seconds_visibility(void);

/** 始终返回 false：主时钟不再显示秒。 */
bool view_clock_seconds_enabled(void);

/**
 * @brief 启动开机自检动画（约 1.25 秒，可重复调用，重复调用无副作用）。
 *
 * 顺序：88:88 全字段点亮 → 四位数字滚动并依次锁定 → 落到真实时间。
 * 动画期间 view_clock_update() 不会覆盖时钟文本，结束后自动恢复。
 * 必须在 view_clock_create() 之后、持 LVGL 锁的情况下调用。
 */
void view_clock_start_boot_anim(void);

/**
 * @brief 按快照刷新内容。
 *
 * @param snap     状态快照
 * @param force    为 true 时无视缓存强制重写文本（用于全屏重绘/首帧）
 */
void view_clock_update(const app_snapshot_t *snap, bool force);

#ifdef __cplusplus
}
#endif

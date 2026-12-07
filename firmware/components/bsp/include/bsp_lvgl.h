/**
 * @file bsp_lvgl.h
 * @brief LVGL v9 在 RLCD 上的移植层。
 *
 * 数据流（与微雪官方 09_LVGL_V9_Test 一致）：
 *   LVGL RGB565 绘制缓冲(PSRAM, 2 x 240KB, FULL)
 *       --flush_cb--> RGB565 阈值量化(0x8000) --> bsp_display_put_pixel()
 *       --> 1bpp 面板帧缓冲(15000 字节) --> SPI 整屏刷新
 *
 * 为什么用 RGB565 而不是 L8：
 *   官方示例（同一块面板上"确认能正常显示"的配置）用 RGB565 + FULL。
 *   与权威配置对齐能排除掉"是不是 L8 混合路径的问题"这一整个变量，
 *   代价是两个绘制缓冲从 120KB 涨到 240KB —— PSRAM 有 8MB，不心疼。
 *
 * 为什么不让 LVGL 直接画 1bpp：
 *   LVGL v9 的 1bpp 输出不做抗锯齿，圆角、斜线、中文笔画会出现硬锯齿。
 *   用 16bpp 让 LVGL 正常抗锯齿，再由移植层按阈值降到 1bit，
 *   中文小字的可读性最好（不要在这里加抖动，见 bsp_display.c 的说明）。
 *
 * 线程模型：
 *   LVGL 本身配置为单线程（LV_OS_NONE），所有 LVGL 调用都必须先取得
 *   bsp_lvgl_lock()。渲染任务在核 1，业务任务在核 0。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 渲染任务参数 */
#define BSP_LVGL_TASK_CORE        1
#define BSP_LVGL_TASK_PRIO        5
/* LVGL v9 的 timer_handler 里会跑布局/绘制回调，调用链比 v8 深；
   首帧全屏绘制（含中文点阵展开、量化、SPI 提交）是栈使用的高峰。
   ★ 这个值必须给足：栈不足会踩坏返回地址，崩溃点看起来会在完全无关的
     地方（甚至是 FreeRTOS 内部），极难反查。官方示例只给 8KB，
     那是 LVGL v8 的水平，不要照抄。 */
#define BSP_LVGL_TASK_STACK       32768
#define BSP_LVGL_TASK_MAX_DELAY   30   /* ms，无活可干时最长休眠 */
#define BSP_LVGL_TASK_MIN_DELAY   2    /* ms，避免空转吃 CPU */
/* 空转时的最小休眠：实测 LVGL 每趟空转要 8ms（布局+定时器扫描），
   33ms 一跳就是 24 趟/秒、200ms/s 的核占用；拉到 40ms 后约 10 趟/秒。 */
/* 空闲时的最长休眠。40ms 时每秒要醒 25 次（每次 ~0.1~0.5ms），
 * 空闲唤醒本身就成了主要开销；拉到 400ms 后只醒 2.5 次/秒。
 * 活动窗口内（按键/网页/开机）仍用 TASK_MAX_DELAY=30ms，保证响应。 */
#define BSP_LVGL_IDLE_DELAY_MS    400
/* LVGL 心跳（lv_tick_inc 的调用周期）。
 *
 * 2ms 时每秒 500 次定时器中断；更重要的是它让 tickless 永远凑不出
 * "空闲 ≥ CONFIG_FREERTOS_IDLE_TIME_BEFORE_SLEEP(3 tick)" 的窗口，
 * 于是 light-sleep 根本不会触发。改成 10ms 后（100 次/秒），
 * 空闲窗口有 10ms 的余量，自动 light-sleep 才有机会生效。
 * LVGL 只要求 1~10ms；我们的界面定时器都是 250ms/1s 级，10ms 完全够。 */
#define BSP_LVGL_TICK_PERIOD_MS   10

/**
 * @brief 初始化 LVGL 与显示端口，并启动渲染任务。
 *
 * 前置条件：bsp_display_init() 已成功返回，且 components/lvgl 已提供 LVGL 源码。
 */
esp_err_t bsp_lvgl_init(void);

/**
 * @brief 只做 LVGL 的纯软件初始化（lv_init + 显示对象 + 绘制缓冲），不碰任何 IO。
 *
 * 为什么单独拆出来：bsp_lvgl_init() 里混了三件性质完全不同的事 ——
 * 「LVGL 软件初始化」「esp_timer 周期回调」「创建渲染任务」。
 * 一旦崩溃，混在一起就无法区分是哪一件引起的。拆开后每步都有日志，
 * 崩溃点可以精确到一个调用。
 */
esp_err_t bsp_lvgl_init_core(void);

/**
 * @brief 是否允许 bsp_lvgl_init() 创建渲染任务。
 *
 * 默认 true。设为 false 时只完成 LVGL/显示/心跳初始化，不创建渲染任务 ——
 * 用于把「LVGL 初始化」和「渲染任务运行」这两件事分开排查。
 * 调用者需要自己在某个任务里周期执行 lv_timer_handler()。
 */
void bsp_lvgl_set_create_task(bool enable);

/** @brief 渲染任务是否已创建。 */
bool bsp_lvgl_task_running(void);

/* ---- 互斥锁：任何 LVGL API 调用前后必须配对 ---------------------------- */

/**
 * @brief 取得 LVGL 锁。
 * @param timeout_ms  -1 表示永久等待
 * @return 是否取到
 */
bool bsp_lvgl_lock(int timeout_ms);

/** @brief 释放 LVGL 锁。 */
void bsp_lvgl_unlock(void);

/**
 * @brief 强制在下一轮渲染中重绘整个屏幕。
 *
 * RLCD 长时间显示静态画面后可能留下轻微残影，长按 KEY 会调用它做一次
 * 全屏重绘来"擦除"。
 */
void bsp_lvgl_invalidate_all(void);

/**
 * @brief 取 LVGL 渲染统计（累计次数 / 累计耗时，us）。
 *
 * 只统计**真正干了活**的那几次 `lv_timer_handler()`（耗时 ≥1ms 才计数），
 * 这样空转唤醒不会把平均值拉低。用来区分"CPU 花在渲染"还是"花在别处"。
 */
void bsp_lvgl_get_render_stats(uint32_t *count, uint32_t *total_us);

/**
 * @brief 取 lv_timer_handler() 的**全部**调用统计（含没画东西的空转）。
 *
 * 和 get_render_stats 的区别：那个只统计 ≥1ms 的"真画了"的帧；
 * 这个连每 33ms 空转一趟都算，用来算"空转本身"的开销。
 */
void bsp_lvgl_get_call_stats(uint32_t *count, uint32_t *total_us);

/**
 * @brief 开关"渲染时持 CPU 最高频锁"（默认开）。
 *
 * 关掉之后渲染会跑在 DFS 的下限频率（用来看 DFS 到底能不能降频）。
 * 仅供排障，正常运行时保持开启，否则渲染会慢 2~3 倍。
 */
void bsp_lvgl_set_pm_lock(bool on);

/**
 * @brief 注册"是否处于活动窗口"的判据（由 app_core 提供）。
 *
 * 只有返回 true 时，渲染期间才持 CPU 高频锁；NULL 表示"永远视为活动"
 * （保持旧行为）。这样 bsp 不需要反向依赖 app_core。
 */
void bsp_lvgl_set_activity_probe(bool (*is_active)(void));

/** @brief 当前是否开启（网页展示用）。 */
bool bsp_lvgl_pm_lock_enabled(void);

/** @brief 最近一次全屏刷新耗时（微秒），用于性能观测。 */
uint32_t bsp_lvgl_last_flush_us(void);

#ifdef __cplusplus
}
#endif

/**
 * @file power_model.h
 * @brief 各部件功耗估算（网页「功耗估算」卡片的数据源）。
 *
 * ★ 这是**模型估算**，不是实测电流。
 *   没有 INA219 这类电流传感器时，唯一能给用户"分项耗电"的办法就是
 *   把"当前各模块的工作状态"（CPU 负载、WiFi/BLE 状态、刷屏占空比）
 *   代进一张按手册典型值写死的表里。
 *
 *   所以卡片上要明确写出"估算"，并且在 §power_plan.md 里给出实测校准
 *   的办法：一旦有了真实测量值，只改 power_model.c 顶部那组常数即可。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 分项数量：CPU / Wi-Fi / 蓝牙 / 屏幕 / PSRAM / 其它 */
#define PWR_BLOCK_COUNT  6

/** 按任务统计的 CPU 占用：最多列出前 8 名 */
#define PWR_TASK_MAX     8
#define PWR_TASK_NAME    14

/** 一个分项。id 用于网页做 CSS 钩子，name 直接显示。 */
typedef struct {
    const char *id;
    const char *name;
    float       ma;
    bool        on;        /**< 该分项当前是否在工作（网页里置灰） */
} pwr_block_t;

/** 一个任务的占用。name 是 FreeRTOS 任务名（截断到 13 字符）。 */
typedef struct {
    char     name[PWR_TASK_NAME];
    float    pct;              /**< 占整个采样窗口的百分比 */
    uint16_t stack_free;       /**< 栈水位：剩余字数 */
    uint16_t stack_total;      /**< 栈水位：申请字数 */
} pwr_task_t;

/** 历史曲线长度（1 Hz 采样，60 点 = 1 分钟） */
#define PWR_HIST_LEN  60

/** 一次采样得到的完整报告。 */
typedef struct {
    float       total_ma;                  /**< 合计估算电流 */
    pwr_block_t block[PWR_BLOCK_COUNT];

    /* ---- 遥测输入：网页上会回显，方便判断"凭什么这么算" ---- */
    int   cpu_pct;                         /**< 非空闲占比 0..100（双核合计） */
    int   idle0_pct;                       /**< 核 0 空闲占比 */
    int   idle1_pct;                       /**< 核 1 空闲占比 */
    int   cpu_mhz;                         /**< 当前主频（DFS 下实时变化） */
    int   cpu_min_mhz;                     /**< DFS 下限；等于 cpu_mhz 表示没开 DFS */
    int   cpu_cur_mhz;                     /**< 最近 1 秒的时间加权平均主频 */
    int   cpu_p80;                         /**< 80 MHz 档位时间占比（%） */
    int   cpu_p240;                        /**< 240 MHz 档位时间占比（%） */
    int   flush_per_s;                     /**< 屏幕刷新次数/秒 */
    int   render_per_s;                    /**< LVGL 真正渲染的次数/秒 */
    int   render_avg_ms;                   /**< 每次渲染平均耗时 */
    bool  wifi_on;
    bool  wifi_ps;                         /**< 是否开了 modem sleep */
    bool  ble_on;
    bool  ble_sleep;                       /**< 固件是否编进了 BT modem sleep */
    bool  pm_enabled;                      /**< 固件是否编进了电源管理 */

    float saveable_ma;                     /**< 按当前配置"还能省多少" */

    /* 按任务的占用（降序，已剔除 IDLE*） */
    pwr_task_t task[PWR_TASK_MAX];
    int        task_count;

    /* ---- 内存（网页"任务管理器"的内存页用）---- */
    int mem_int_free_kb;       /**< 内部 RAM 空闲 */
    int mem_int_min_kb;        /**< 内部 RAM 历史最小 */
    int mem_int_big_kb;        /**< 内部 RAM 最大连续块 */
    int mem_psram_free_kb;     /**< PSRAM 空闲 */
    int mem_int_total_kb;      /**< 内部 RAM 总量（画进度条用） */
    int mem_psram_total_kb;    /**< PSRAM 总量 */

    /* ---- 60 点历史（1 Hz）---- */
    int      hist_len;
    uint8_t  hist_cpu[PWR_HIST_LEN];     /**< CPU 占用 %（双核平均） */
    uint8_t  hist_c0[PWR_HIST_LEN];      /**< 核 0 占用 % */
    uint8_t  hist_c1[PWR_HIST_LEN];      /**< 核 1 占用 % */
    uint16_t hist_ma[PWR_HIST_LEN];      /**< 合计电流 mA */
    uint16_t hist_mem_kb[PWR_HIST_LEN];  /**< 内部 RAM 空闲 KB */
} power_report_t;

/** @brief 初始化（启动 1 Hz 自采样定时器；之前的实现只在网页请求时采样）。 */
esp_err_t power_model_init(void);

/**
 * @brief 由"系统心跳"每秒调用一次，驱动采样。
 *
 * 早期实现是自己建一个 1 Hz 的 esp_timer；为了减少周期唤醒源，改成由
 * 已有的 1 Hz 任务（sensors）驱动。1 Hz 以下没人调也没关系，网页读到的是缓存。
 */
void power_model_tick(void);

/**
 * @brief 登记某个任务的栈总量（字），供"任务管理器"算栈使用率。
 *
 * FreeRTOS 只提供 `usStackHighWaterMark`（剩余字数），拿不到申请总量，
 * 所以在创建任务时由调用方登记一次即可。
 */
void power_model_note_stack(const char *name, uint32_t words);

/**
 * @brief 采样一次。
 *
 * 内部保留上次采样的计数器，**两次调用间隔建议 ≥200ms**（间隔太短，
 * CPU 负载的统计噪声会很大）。间隔不足时返回上次的结果。
 *
 * 线程：sensors 的 1Hz tick 与 httpd 的按需读取会并发；内部用互斥锁
 * 串行化采样，并返回**结构体副本**，不会读到撕裂的中间状态。
 */
power_report_t power_model_sample(void);

/** @brief 一行模型说明（写进日志/网页脚注）。 */
const char *power_model_note(void);

#ifdef __cplusplus
}
#endif

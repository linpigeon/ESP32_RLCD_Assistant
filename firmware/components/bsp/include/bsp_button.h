/**
 * @file bsp_button.h
 * @brief 板载两枚侧边按键（均为低电平有效，已确认于原厂 board_cfg）。
 *
 *   BOOT 键 = GPIO0    上电时按住会进入下载模式，运行期可作普通按键
 *   KEY  键 = GPIO18   用户按键
 *
 * 交互约定（本工程）：
 *   单击 KEY   → 右侧日程面板切换「今日 / 明日」
 *   双击 KEY   → 立刻刷新天气与时间
 *   长按 KEY   → 手动屏幕重绘（清残影）
 *   单击 BOOT  → 切换时间格式 12/24 小时
 *   长按 BOOT  → 预留（后续功能）
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BSP_BTN_KEY_PIN   18
#define BSP_BTN_BOOT_PIN  0

typedef enum {
    BSP_BTN_KEY = 0,
    BSP_BTN_BOOT,
    BSP_BTN_COUNT,
} bsp_btn_id_t;

typedef enum {
    BSP_BTN_EVT_NONE = 0,
    BSP_BTN_EVT_CLICK,
    BSP_BTN_EVT_DOUBLE_CLICK,
    BSP_BTN_EVT_LONG_PRESS,   /**< 持续按住时触发一次（长按判定到达时） */
    BSP_BTN_EVT_RELEASE,
} bsp_btn_event_t;

/** 按键事件回调。在按键扫描任务上下文执行，务必不要阻塞。 */
typedef void (*bsp_btn_cb_t)(bsp_btn_id_t id, bsp_btn_event_t evt, void *user);

/** @brief 初始化 GPIO，创建一个 5ms 周期的扫描任务。 */
esp_err_t bsp_button_init(bsp_btn_cb_t cb, void *user);

/** @brief 当前是否按下（供 UI 显示"按键提示"用，可选）。 */
bool bsp_button_is_pressed(bsp_btn_id_t id);

#ifdef __cplusplus
}
#endif

/**
 * @file view_status.h
 * @brief 左下区：电池 / Wi-Fi / 蓝牙 / 室内温湿度 四格状态 + 底部信息行。
 *
 * 布局（面板 244x102）：
 *
 *   +--------------------------------------------+
 *   |  [电池]   |  [WIFI]   |  [蓝牙]  |  [室内]  |   <- 16x16 图标 (y=12)
 *   |   78%     |  已连接    |  已开启  |  24.5℃   |   <- 16px 数值 (y=32)
 *   |  电量     |  -58dBm   |  广播中  |  湿度48% |   <- 11px 副行 (y=52)
 *   | ------------------------------------------ |   <- y=76 分隔线
 *   |  湿度 48%   ·   4.02V   ·   正在充电         |   <- 12px 纯黑 (y=80)
 *   +--------------------------------------------+
 *
 * 四格用 3 条竖线分隔，竖线从 y=10 到 y=72。
 */

#pragma once

#include "app_state.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 创建视图（parent 应为左下区的卡片容器）。 */
void view_status_create(lv_obj_t *parent);

/** 按快照刷新内容。 */
void view_status_update(const app_snapshot_t *snap, bool force);

/** 100ms 轻量刷新状态栏语音麦克风图标（无需复制整份快照）。 */
void view_status_update_voice(const app_host_t *host);

#ifdef __cplusplus
}
#endif

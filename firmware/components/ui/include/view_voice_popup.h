/**
 * @file view_voice_popup.h
 * @brief 主界面居中语音交互弹窗：唤醒/对话期间显示状态与文字内容，结束对话回到 idle 后自动隐藏。
 */

#pragma once

#include "app_state.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 在根屏幕上创建语音弹窗（应晚于各主卡片创建以保证置顶）。 */
void view_voice_popup_create(lv_obj_t *screen);

/** 按 host 快照刷新弹窗可见性与文本内容。 */
void view_voice_popup_update(const app_host_t *host, bool force);

#ifdef __cplusplus
}
#endif

/**
 * @file ui.c
 * @brief 界面的创建与刷新调度。
 *
 * 刷新机制：
 *   LVGL 配置为单线程（LV_USE_OS=0），所以界面更新统一由一个 lv_timer
 *   在渲染任务里驱动，而不是另开 FreeRTOS 任务 —— 这样天然避免了
 *   跨线程碰 LVGL 对象的问题。
 *
 *   1 秒周期做两件事：
 *     1) 拉一份 app_state 快照，分发给各视图（视图内部做变化检测，
 *        文本没变就不碰控件，因此不会产生无谓的重绘）；
 *     2) 若 app_state 的 redraw_serial 变了（说明有结构性数据变化，
 *        例如天气刚更新完），做一次全屏重绘，保证抖动图案在整屏上
 *        保持一致——RLCD 上局部重绘容易看出接缝。
 *   上位机视图另有 100ms 定时器，只复制轻量 host 快照；遥测包不再触发
 *   redraw_serial，避免 100ms 数据流退化成持续全屏重绘。
 */

#include "ui.h"

#include <string.h>

#include "app_state.h"
#include "bsp_display.h"
#include "bsp_lvgl.h"
#include "esp_log.h"
#include "lvgl.h"
#include "ui_boot_progress.h"
#include "ui_theme.h"
#include "view_clock.h"
#include "view_host.h"
#include "view_schedule.h"
#include "view_status.h"
#include "view_voice_popup.h"

static const char *TAG = "ui";

/* -------------------------------------------------------------------------- */
static volatile bool s_refresh_pending = false;
static uint32_t s_last_redraw_serial = 0;
static lv_obj_t *s_scr = NULL;
static lv_timer_t *s_ui_timer = NULL;

/* ==========================================================================
 * 手动刷新请求（可由任意任务调用）
 * ========================================================================== */
bool ui_request_weather_refresh(void)
{
    s_refresh_pending = true;
    return true;
}

/* 秒显示开关：关掉后不再每秒重绘（省电模式用） */
void ui_set_seconds_enabled(bool enabled)
{
    view_clock_set_seconds_enabled(enabled);

    /* 立刻在 LVGL 上下文里隐藏/显示秒标签，避免切电池模式后残留 ":ss"。
     * 拿不到锁时由 1Hz view_clock_update() 兜底。 */
    if (bsp_lvgl_lock(100)) {
        view_clock_apply_seconds_visibility();
        bsp_lvgl_unlock();
    }
}

bool ui_seconds_enabled(void)
{
    return view_clock_seconds_enabled();
}

bool ui_take_weather_refresh_request(void)
{
    if (!s_refresh_pending) {
        return false;
    }
    s_refresh_pending = false;
    return true;
}

/* ==========================================================================
 * 面板搭建
 * ========================================================================== */
static lv_obj_t *make_panel(lv_coord_t x, lv_coord_t y, lv_coord_t w, lv_coord_t h)
{
    lv_obj_t *p = ui_create_panel(s_scr);
    lv_obj_set_pos(p, x, y);
    lv_obj_set_size(p, w, h);
    ui_apply_card_style(p);
    return p;
}

/* ==========================================================================
 * 周期刷新
 * ========================================================================== */
static void ui_timer_cb(lv_timer_t *timer)
{
    (void)timer;

    static bool first = true;
    app_snapshot_t snap;
    app_state_snapshot(&snap);

    const bool force = first || (snap.prefs.redraw_serial != s_last_redraw_serial);
    if (force) {
        s_last_redraw_serial = snap.prefs.redraw_serial;
    }

    view_clock_update(&snap, force);
    view_status_update(&snap, force);
    view_host_update_local(&snap, force);
    view_host_update(&snap.host, force);
    view_schedule_update(&snap, force);
    view_voice_popup_update(&snap.host, force);

    if (first) {
        first = false;
        ESP_LOGI(TAG, "首帧渲染完成（全屏重绘）");
    }
}

/** 主机遥测与板端语音独立刷新：100ms 实时响应状态栏麦克风与语音弹窗，不复制整份 app_state。 */
static void host_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    app_host_t host;
    if (app_state_host_snapshot(&host) == ESP_OK) {
        view_host_update(&host, false);
        view_status_update_voice(&host);
        view_voice_popup_update(&host, false);
    }
}

/* ==========================================================================
 * 初始化
 * ========================================================================== */
esp_err_t ui_init(void)
{
    s_scr = lv_obj_create(NULL);
    if (s_scr == NULL) {
        return ESP_ERR_NO_MEM;
    }
    lv_screen_load(s_scr);
    ui_theme_apply_screen(s_scr);

    /* ---- 左上：时钟 + 今日天气 ---------------------------------------- */
    lv_obj_t *p_clock = make_panel(P_CLOCK_X, P_CLOCK_Y, P_CLOCK_W, P_CLOCK_H);
    view_clock_create(p_clock);

    /* ---- 左下：通知栏 -------------------------------------------------- */
    lv_obj_t *p_status = make_panel(P_STATUS_X, P_STATUS_Y, P_STATUS_W, P_STATUS_H);
    view_status_create(p_status);

    /* ---- 左下两张独立卡片：AI 额度·Agent 卡 + PC 资源·媒体卡 ----------- */
    lv_obj_t *p_ai = make_panel(P_AI_X, P_AI_Y, P_AI_W, P_AI_H);
    lv_obj_t *p_pc = make_panel(P_PC_X, P_PC_Y, P_PC_W, P_PC_H);
    view_host_create(p_ai, p_pc);

    /* ---- 右：日日程 ---------------------------------------------------- */
    lv_obj_t *p_sched = make_panel(P_SCHED_X, P_SCHED_Y, P_SCHED_W, P_SCHED_H);
    view_schedule_create(p_sched);

    /* ---- 顶层浮窗：语音唤醒/对话弹窗（高于全部主卡片） ------------------ */
    view_voice_popup_create(s_scr);

    /* ---- 1Hz 刷新 ------------------------------------------------------ */
    lv_timer_t *t = lv_timer_create(ui_timer_cb, 1000, NULL);
    lv_timer_t *host_t = lv_timer_create(host_timer_cb, 100, NULL);
    if (t == NULL || host_t == NULL) {
        ESP_LOGE(TAG, "创建刷新定时器失败");
        return ESP_ERR_NO_MEM;
    }
    s_ui_timer = t;

    /* 先跑一次，别让屏幕空着等 1 秒 */
    ui_timer_cb(NULL);

    ESP_LOGI(TAG, "界面已构建: 左上 %dx%d @(%d,%d), 左下 %dx%d @(%d,%d), 右栏 %dx%d @(%d,%d)",
             P_CLOCK_W, P_CLOCK_H, P_CLOCK_X, P_CLOCK_Y,
             P_STATUS_W, P_STATUS_H, P_STATUS_X, P_STATUS_Y,
             P_SCHED_W, P_SCHED_H, P_SCHED_X, P_SCHED_Y);
    return ESP_OK;
}

void ui_present_main(void)
{
    if (s_scr == NULL) {
        return;
    }
    ui_timer_cb(NULL);       /* 先按当前系统时间刷新缓存，再清屏显示 */
    (void)bsp_display_clear_and_flush(RLCD_WHITE);
    lv_screen_load(s_scr);
    ui_boot_progress_destroy();
    lv_obj_invalidate(s_scr);
    lv_refr_now(lv_display_get_default());
}

void ui_schedule_scroll(int delta)
{
    if (!bsp_lvgl_lock(100)) {
        return;
    }
    view_schedule_scroll(delta);
    if (s_ui_timer != NULL) {
        lv_timer_ready(s_ui_timer);
    }
    bsp_lvgl_unlock();
}

void ui_schedule_calendar_toggle(void)
{
    if (!bsp_lvgl_lock(100)) {
        return;
    }
    view_schedule_calendar_toggle();
    if (s_ui_timer != NULL) {
        lv_timer_ready(s_ui_timer);
    }
    bsp_lvgl_unlock();
}

void ui_schedule_set_mode(int mode)
{
    if (mode < 0 || mode > 2) {
        return;
    }
    if (!bsp_lvgl_lock(100)) {
        return;
    }
    view_schedule_set_mode((sched_view_mode_t)mode);
    if (s_ui_timer != NULL) {
        lv_timer_ready(s_ui_timer);
    }
    bsp_lvgl_unlock();
}

int ui_schedule_get_mode(void)
{
    return (int)view_schedule_get_mode();
}

void ui_schedule_mark_dirty(void)
{
    view_schedule_mark_dirty();
}

void ui_refresh_now(void)
{
    /* 将重绘派发给 lvgl 渲染任务的定时器，避免按键等小栈任务（4 KB）
     * 在自身栈上叠加 app_snapshot_t + sched_day_t 导致栈溢出。 */
    if (!bsp_lvgl_lock(100)) {
        return;
    }
    if (s_ui_timer != NULL) {
        lv_timer_ready(s_ui_timer);
    }
    bsp_lvgl_unlock();
}

void ui_schedule_changed(void)
{
    /* 不取 LVGL 锁：只置标志，真正的重新读取发生在 UI 的 1Hz 刷新里 */
    view_schedule_mark_dirty();
}

int ui_current_sched_view(void)
{
    int offset = 0;
    if (app_state_lock(100)) {
        offset = (int)app_state_raw()->prefs.sched_day_offset;
        app_state_unlock();
    }
    return offset;
}

void ui_start_boot_anim(void)
{
    /* 递归锁：万一调用方已经持有 LVGL 锁也不会死锁 */
    if (bsp_lvgl_lock(-1)) {
        view_clock_start_boot_anim();
        bsp_lvgl_unlock();
    }
}

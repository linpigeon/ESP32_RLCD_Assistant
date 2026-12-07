/**
 * @file net_services.h
 * @brief Wi-Fi 连接、SNTP 校时、BLE 状态指示。
 *
 * 分工（FreeRTOS 任务）：
 *   net_wifi_start()  只做初始化和首次连接触发，非阻塞
 *   net_time_start()  注册 SNTP，同步成功后回调
 *   net_ble_start()   启动 BLE 广播（几十字节负载），供状态栏指示灯与后续扩展
 *
 * 所有状态变化都会写入 app_state，UI 侧只读快照。
 */

#pragma once

#include <stdbool.h>

#include "esp_err.h"
#include "net_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/** SNTP 首次同步成功时调用（在 LwIP/SNTP 任务上下文，勿阻塞）。 */
typedef void (*net_time_sync_cb_t)(void *user);

/**
 * @brief 应用时区、初始化 netif/事件循环、Wi-Fi station 并开始连接。
 *
 * @param cfg  配置（内部会拷贝，调用者可释放）
 */
esp_err_t net_wifi_start(const app_config_t *cfg);

/** @brief 是否已连上并取得 IP。 */
bool net_is_connected(void);

/** @brief 当前信号强度（dBm），未连接返回 0。 */
int8_t net_rssi(void);

/** @brief 当前 IPv4 字符串，未连接返回 ""。 */
const char *net_ip_string(void);

/** @brief 主动断开并重连（双击 KEY 触发）。 */
esp_err_t net_wifi_reconnect(void);

/**
 * @brief 切换 Wi-Fi 省电档（电池供电时用更深的 modem sleep）。
 *
 * @param save true = 深省电（WIFI_PS_MAX_MODEM），false = 常规（MIN_MODEM）
 */
void net_wifi_set_ps_mode(bool save);

/* ==========================================================================
 * Wi-Fi 按需（电池模式）：默认关射频，定时开窗口做同步
 * ========================================================================== */

/**
 * @brief 打开/关闭 Wi-Fi 按需模式（由电源模式切换调用）。
 *
 * 关闭时（插电）保持射频常开；打开时（电池）默认关射频，
 * 只在窗口内（开机 120 秒 / 每个周期 60 秒 / 按键唤醒 300 秒）才开。
 */
void net_duty_set_enabled(bool on);

/** @brief 正在按需模式吗（网页显示用）。 */
bool net_duty_enabled(void);

/** @brief 每秒调用一次（挂在系统心跳上）。 */
void net_duty_tick(void);

/** @brief 手动开一个窗口（按键/网页"唤醒 Wi-Fi"）。 */
void net_duty_wake(uint32_t seconds);

/** @brief 主机遥测活跃时暂时关闭 modem sleep；超时后由 tick 恢复原省电档。 */
void net_host_activity(uint32_t duration_ms);

/** @brief 当前窗口是否开着。 */
bool net_duty_window_open(void);

/** @brief 距离下一次自动开窗还有多少秒（0 = 正在窗口内）。 */
uint32_t net_duty_next_in_s(void);

/** @brief 调整周期与窗口（网页可配）。 */
void net_duty_set_params(uint32_t period_s, uint32_t window_s);

/** @brief 三个外部服务（天气 / 电费 / 校时）是否都拿到过数据。 */
bool net_services_ready(void);

/** 排障：三项就绪状态（天气/电费/校时）。 */
void net_services_ready_debug(bool *w, bool *e, bool *n);

/** @brief 当前 Wi-Fi 是否处于深度 modem sleep（MAX_MODEM）。 */
bool net_wifi_deep_ps(void);

/** @brief 测试用：直接开/关 Wi-Fi 射频（关掉后网页会不可达）。 */
void net_wifi_power_test(bool on);

/**
 * @brief 按官方《Wi-Fi 场景低功耗模式》推荐配置启用 Auto Light-sleep。
 *
 *   esp_pm_configure(240, XTAL(40), light_sleep_enable = true)
 *   Wi-Fi 保持连接 + WIFI_PS_MIN_MODEM（**不关射频**）
 *
 * 文档实测该配置在 DTIM1 下平均电流 2.45mA。
 */
void net_wifi_apply_official_ls(void);

/**
 * @brief 只设置 POSIX 时区（setenv TZ + tzset），不启动 SNTP。
 *
 * 必须在读取 RTC 之前调用：RTC 驱动用 localtime/mktime 存取本地墙钟，
 * 时区未建立时 mktime 会把同一串年月日时当成 UTC，导致开机时间差 8 小时。
 * 本函数幂等，不依赖 lwIP/tcpip。
 */
void net_apply_timezone(const char *tz);

/**
 * @brief 启动 SNTP。首次同步成功后会回调 cb，并写 app_state。
 *
 * ★ 真正的 RTC 回写不在 SNTP 回调里做（回调上下文不适合 I2C 阻塞）：
 *   回调只置一个“需要回写 RTC”的标志，由 net_task 轮询
 *   net_time_take_rtc_sync_request() 后在普通任务里完成。
 *
 * @param tz  POSIX 时区字符串，如 "CST-8"
 */
esp_err_t net_time_start(const char *tz, net_time_sync_cb_t cb, void *user);

/**
 * @brief 取出并清除“SNTP 已成功，需要回写 RTC”标志。
 *
 * 只有真正收到 SNTP 同步回调后才会返回 true；restart 后不会立即置位。
 * 可在任意任务调用，内部用临界区保护，不阻塞。
 */
bool net_time_take_rtc_sync_request(void);

/** @brief 最近一次 SNTP 同步距今的秒数；从未同步返回 -1。 */
int64_t net_time_seconds_since_sync(void);

/**
 * @brief 启动 BLE 广播（仅广播，不提供任何 GATT 服务）。
 *
 * 用途：状态栏「蓝牙连接状态」指示；同时为后续接入手机 App / 配网留接口。
 */
esp_err_t net_ble_start(const char *device_name);

/** @brief 停止 BLE 广播，返回当前已连接客户端数。 */
uint8_t net_ble_stop(void);

/**
 * @brief 运行期修改 SNTP 服务器并立即重新校时（网页控制台用）。
 *
 * 传 NULL 或空串表示该项保持不变。最多 3 个服务器，内部会拷贝字符串。
 */
void net_time_set_servers(const char *s1, const char *s2, const char *s3);

#ifdef __cplusplus
}
#endif

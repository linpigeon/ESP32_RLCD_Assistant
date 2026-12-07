/**
 * @file web_server.h
 * @brief 内置网页控制台：OTA 升级 / 日程上传同步 / 日志查看 / 当前状态。
 *
 * 提供的接口（全部是纯 HTTP，浏览器直接打开 `http://<设备IP>/` 即可）：
 *
 *   GET  /                    内嵌网页（gzip，公开）
 *   GET  /api/state           时钟、Wi-Fi、电量、室内、天气、电费、日程计数、内存（公开）
 *   GET  /api/logs?tail=N     最近 N 字节运行日志（text/plain，公开）
 *   GET  /api/sched?all=1     导出全部日程（JSON，公开）
 *   GET  /api/sched?date=...  某一天的日程（公开）
 *   GET  /api/config          当前服务地址 + key_set/pass_set（**需要令牌**）
 *   POST /api/config          修改服务地址（**需要令牌**；秘密留空/掩码=保持，null=清除）
 *   GET/POST /api/quota       本机额度配置（**需要令牌**；只回 key_set，不回密钥）
 *   POST /api/quota/refresh   立即查询一次额度（**需要令牌**）
 *   POST /api/sched           {"mode":"replace"|"append","items":[...]}（**需要令牌**）
 *   GET/POST /api/calendar/ics 下载/保存 SD 卡上的原始 ICS（**需要令牌**）
 *   POST /api/calendar/ics/import?days=N 解析 ICS 并原子替换日程（**需要令牌**）
 *   GET/POST /api/file?name=... 下载/保存 SD 卡 data 目录文件（**需要令牌**）
 *   POST /api/ota             请求体是 .bin 原始字节（**需要令牌**）
 *   POST /api/reboot          重启（**需要令牌**）
 *   其余 /api/pm*、/api/wifi、/api/halt、/api/lsleep*、/api/psrc、/api/ui、
 *   /api/wifiduty 等排障接口同样**需要令牌**。
 *
 * 鉴权方式：
 *   `Authorization: Bearer <管理令牌>`。令牌首次启动时由 esp_random() 生成
 *   （32 字节 → 64 位十六进制），存入默认 NVS 命名空间 "appsec"，
 *   只在首次生成时通过串口打印一次；不会出现在 /api/state、HTML 或日志里。
 *   浏览器把令牌放在 sessionStorage（关闭标签页即失效）。
 *
 * 资源占用（实用值，见 README §17）：
 *   · Flash：httpd + 处理器约 40 KB，网页 gzip 后约 12 KB
 *   · 内部 RAM：httpd 任务栈默认 8 KB（其余缓冲按连接数）
 *   · 不占 PSRAM，除日志环形缓冲（由 log_capture 分配）
 *
 * ⚠ 页面仍是 HTTP（无 TLS），只适合可信局域网；需要公网访问请放到
 *   HTTPS 反向代理后面。令牌不能替代传输加密。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief 启动内置网页服务器（幂等）。
 *
 * 调用前提：lwIP 已经初始化（`net_wifi_start()` 之后）。
 *
 * @param port 监听端口，通常 80
 */
esp_err_t web_server_start(uint16_t port);

/** @brief 供 UDP/BLE 共享同一管理令牌；指针由服务器持有，不得释放。 */
esp_err_t web_server_admin_token(const char **token);

/** @brief 停止服务器（一般用不到，保留给"关掉网页省电"的场景）。 */
void web_server_stop(void);

/** @brief 服务器是否在跑。 */
bool web_server_running(void);

#ifdef __cplusplus
}
#endif

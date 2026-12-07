#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BSP_SDCARD_MOUNT_POINT   "/sdcard"
#define BSP_SDCARD_CALENDAR_DIR  BSP_SDCARD_MOUNT_POINT "/calendar"
#define BSP_SDCARD_OTA_DIR       BSP_SDCARD_MOUNT_POINT "/ota"
#define BSP_SDCARD_DATA_DIR      BSP_SDCARD_MOUNT_POINT "/data"
#define BSP_SDCARD_LOG_DIR       BSP_SDCARD_MOUNT_POINT "/log"

esp_err_t bsp_sdcard_init(void);
bool bsp_sdcard_is_mounted(void);
uint64_t bsp_sdcard_capacity_bytes(void);

/**
 * @brief 确保 /sdcard/{calendar,ota,data,log} 都存在（mkdir 已存在忽略）。
 *
 * 挂载失败或任一目录创建失败返回 false。运行期目录项丢失时（例如 OTA 期间
 * FAT 目录项异常后出现 rename ENOENT、写 /sdcard/calendar 报 ENOENT），
 * 网页/日志模块可以调用它把目录补齐，实现自愈，而不必重启设备。
 *
 * 注意：它只补目录，不会动目录里的文件。
 */
bool bsp_sdcard_ensure_dirs(void);

/**
 * @brief 查询 FAT 文件系统的总容量与剩余空间。
 *
 * 内部调用 esp_vfs_fat_info(BSP_SDCARD_MOUNT_POINT, ...)，所以报的是
 * 文件系统视角的可用空间（已扣掉簇开销），不是裸卡 CSD 容量。
 *
 * @param[out] total_bytes 总字节数（可为 NULL）
 * @param[out] free_bytes  剩余字节数（可为 NULL）
 * @return true 成功；未挂载或 VFS 查询失败返回 false（输出被清零）。
 */
bool bsp_sdcard_usage(uint64_t *total_bytes, uint64_t *free_bytes);

#ifdef __cplusplus
}
#endif

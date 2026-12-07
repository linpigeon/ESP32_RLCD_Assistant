#include "bsp_sdcard.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "driver/sdmmc_host.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"

static const char *TAG = "sdcard";
static sdmmc_card_t *s_card;

/** 建目录，已存在不算错。返回 true 表示目录现在确实存在（或创建成功）。 */
static bool make_dir(const char *path)
{
    if (mkdir(path, 0775) == 0) {
        return true;
    }
    if (errno == EEXIST) {
        return true;
    }
    ESP_LOGW(TAG, "创建目录失败 %s: %s", path, strerror(errno));
    return false;
}

bool bsp_sdcard_ensure_dirs(void)
{
    if (!bsp_sdcard_is_mounted()) {
        return false;
    }

    /* 四个目录都要试一遍，不在第一个失败处返回：
     * 目录项丢失往往是一次丢一批，能补几个是几个（日志目录尤其重要）。 */
    bool ok = true;
    ok = make_dir(BSP_SDCARD_CALENDAR_DIR) && ok;
    ok = make_dir(BSP_SDCARD_OTA_DIR) && ok;
    ok = make_dir(BSP_SDCARD_DATA_DIR) && ok;
    ok = make_dir(BSP_SDCARD_LOG_DIR) && ok;
    return ok;
}

esp_err_t bsp_sdcard_init(void)
{
    if (s_card != NULL) {
        return ESP_OK;
    }

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {
        .format_if_mount_failed = false,
        .max_files = 8,
        .allocation_unit_size = 16 * 1024,
        .disk_status_check_enable = true,
    };
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.max_freq_khz = SDMMC_FREQ_DEFAULT;

    sdmmc_slot_config_t slot_config = SDMMC_SLOT_CONFIG_DEFAULT();
    slot_config.width = 1;
    slot_config.clk = GPIO_NUM_38;
    slot_config.cmd = GPIO_NUM_21;
    slot_config.d0 = GPIO_NUM_39;

    esp_err_t err = esp_vfs_fat_sdmmc_mount(BSP_SDCARD_MOUNT_POINT, &host,
                                             &slot_config, &mount_config, &s_card);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "SD 卡不可用: %s（不格式化，继续使用 Flash 存储）",
                 esp_err_to_name(err));
        s_card = NULL;
        return err;
    }

    sdmmc_card_print_info(stdout, s_card);
    /* 开机补齐四个目录；运行期网页/日志模块还会再调用它做自愈。 */
    if (!bsp_sdcard_ensure_dirs()) {
        ESP_LOGW(TAG, "部分目录创建失败，SD 功能可能不可用（不阻塞启动）");
    }
    ESP_LOGI(TAG, "已挂载 FAT 卡到 %s，容量 %llu MB", BSP_SDCARD_MOUNT_POINT,
             (unsigned long long)(bsp_sdcard_capacity_bytes() / (1024ULL * 1024ULL)));
    return ESP_OK;
}

bool bsp_sdcard_is_mounted(void)
{
    if (s_card == NULL) {
        return false;
    }
    /* 严禁绕过 FatFS 锁直接调用非线程安全的裸 SDMMC 状态查询；
     * 通过 opendir() 走 VFS/FatFS 卷锁，同时触发 disk_status_check_enable 探活。 */
    DIR *dir = opendir(BSP_SDCARD_MOUNT_POINT);
    if (dir == NULL) {
        return false;
    }
    (void)closedir(dir);
    return true;
}

uint64_t bsp_sdcard_capacity_bytes(void)
{
    if (s_card == NULL) {
        return 0;
    }
    return (uint64_t)s_card->csd.capacity * s_card->csd.sector_size;
}

bool bsp_sdcard_usage(uint64_t *total_bytes, uint64_t *free_bytes)
{
    if (total_bytes != NULL) {
        *total_bytes = 0;
    }
    if (free_bytes != NULL) {
        *free_bytes = 0;
    }
    if (!bsp_sdcard_is_mounted()) {
        return false;
    }

    /* 注意变量名不能叫 free：会和 libc 的 free() 撞名 */
    uint64_t total = 0;
    uint64_t freeb = 0;
    if (esp_vfs_fat_info(BSP_SDCARD_MOUNT_POINT, &total, &freeb) != ESP_OK) {
        return false;
    }
    if (total_bytes != NULL) {
        *total_bytes = total;
    }
    if (free_bytes != NULL) {
        *free_bytes = freeb;
    }
    return true;
}

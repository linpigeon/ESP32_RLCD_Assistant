/**
 * @file json_mem.c
 * @brief cJSON 的 malloc/free 钩子指向 PSRAM（修复 D1/D2：日程导入导出 abort）。
 *
 * 为什么要改分配器：
 *   cJSON 默认用 libc 的 malloc()，在 ESP-IDF 里就是**内部 RAM**。194 条日程
 *   的 JSON 文本约 29KB，会被解析成约 1500 个 cJSON 节点（每个节点 cJSON
 *   结构 64 字节 + key/valuestring 各自的字符串缓冲），合计约 100KB。
 *   实测此时内部 RAM 空闲只剩 43~50KB，于是：
 *     · POST /api/sched（D1）：解析到一半把内部堆吃光，Wi-Fi 的 ppTask
 *       随后在事件处理里分配失败，ESP_ERROR_CHECK abort
 *       （esp_phy/src/phy_common.c:126 phy_track_pll_init / esp_timer_create）；
 *     · GET /api/sched?all=1（D2）：导出时 cJSON 的打印树同样在内部 RAM，
 *       响应 26KB，间歇性触发同一个 abort。
 *   本工程的 PSRAM 有 8MB，把 cJSON 的节点和打印缓冲放到 PSRAM 后，内部
 *   RAM 水位与"今天有几条日程"彻底解耦。
 *
 * 做法（不改变任何 JSON 语义/接口）：
 *   · malloc：先 heap_caps_malloc(SPIRAM|8BIT)，失败回退 INTERNAL|8BIT，
 *     两者都失败才返回 NULL —— 保住"没有 PSRAM 也能工作"的降级路径；
 *   · free：直接用 libc free()。heap_caps_malloc 与 malloc 走的是同一条
 *     堆（只是带能力标记），free() 释放 heap_caps_malloc 的内存完全合法；
 *     指针为 NULL 时直接返回（libc 本身也允许 free(NULL)，这里显式写出来
 *     是为了让"cJSON 传 NULL"的路径零分支）。
 *
 * 注意：cJSON 一旦使用自定义 hook，内部的 reallocate 会被置空，打印缓冲
 * 的增长改成"新分配 + memcpy + 释放旧块"。峰值会短暂多占一份缓冲，但这些
 * 内存全在 PSRAM 里，不影响内部 RAM 水位。
 *
 * 全局 hook 必须在第一次 cJSON 分配之前设好，所以由 app_main 在启动 banner
 * 之后、log_capture_start() 之前调用 app_json_mem_init()。
 */
#include "json_mem.h"

#include <stdlib.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "jsonmem";

/** cJSON 的 malloc 钩子：PSRAM 优先，失败回退内部 RAM。 */
static void *json_malloc(size_t sz)
{
    void *p = heap_caps_malloc(sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p != NULL) {
        return p;
    }
    /* 没有 PSRAM / PSRAM 碎片化时的兜底：至少让功能可用，而不是直接 OOM */
    return heap_caps_malloc(sz, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

/** cJSON 的 free 钩子：heap_caps_malloc 的块由 libc free() 释放。 */
static void json_free(void *ptr)
{
    if (ptr == NULL) {
        return;
    }
    free(ptr);
}

void app_json_mem_init(void)
{
    cJSON_Hooks hooks = {
        .malloc_fn = json_malloc,
        .free_fn = json_free,
    };
    cJSON_InitHooks(&hooks);
    ESP_LOGI(TAG, "cJSON 分配器已切到 PSRAM（失败回退内部 RAM）");
}

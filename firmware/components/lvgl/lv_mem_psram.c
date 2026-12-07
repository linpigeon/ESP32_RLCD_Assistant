/**
 * @file lv_mem_psram.c
 * @brief LVGL 的自定义内存后端：对象/样式/文本全部从 PSRAM 分配。
 *
 * 为什么要接管：LVGL v9 的 `LV_USE_STDLIB_MALLOC = LV_STDLIB_CLIB` 直接走
 * `malloc()`，而 `CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL = 4096` 意味着
 * **小于 4KB 的分配一律落在内部 RAM**。LVGL 的每个对象都是几百字节，
 * 界面上 150 多个对象于是常驻内部 RAM 三四十 KB —— 而内部 RAM 正是
 * TLS 握手和 OTA 最吃紧的资源。
 *
 * 换成 `LV_STDLIB_CUSTOM` 后由本文件提供 `lv_malloc_core()` 等函数，
 * 优先从 PSRAM 分配，PSRAM 不够时才退回内部 RAM。这样：
 *   · 内部 RAM 空出约 30~40KB（给 TLS/OTA 用）；
 *   · 界面对象访问走 PSRAM，1Hz 刷新的场景下完全感觉不到慢。
 *
 * 注意：LVGL 要求同时提供 lv_mem_init/deinit/add_pool/remove_pool，
 * 因为 CLIB 后端把它们和 lv_malloc_core 放在同一个编译单元里。
 */

#include <stddef.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "lvgl.h"

/* 这两个分支由 lv_conf.h 的 LV_USE_STDLIB_MALLOC 决定；用 CLIB 时本文件整体为空，
   避免和 lvgl 组件里的 lv_mem_core_clib.c 重复定义。 */
#if LV_USE_STDLIB_MALLOC == LV_STDLIB_CUSTOM

/** 先 PSRAM，再内部 RAM；两个都失败才返回 NULL。 */
static void *psram_first(size_t size)
{
    void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    return p;
}

void lv_mem_init(void)
{
    /* 无需初始化：直接用堆 */
}

void lv_mem_deinit(void)
{
    /* 什么都不做，和 CLIB 后端一致 */
}

lv_mem_pool_t lv_mem_add_pool(void *mem, size_t bytes)
{
    (void)mem;
    (void)bytes;
    return NULL;        /* 不支持静态池 */
}

void lv_mem_remove_pool(lv_mem_pool_t pool)
{
    (void)pool;
}

void *lv_malloc_core(size_t size)
{
    return psram_first(size);
}

void *lv_realloc_core(void *p, size_t new_size)
{
    /* heap_caps_realloc 认识两个堆里的指针，不用我们判断来源 */
    void *np = heap_caps_realloc(p, new_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (np == NULL) {
        np = heap_caps_realloc(p, new_size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    return np;
}

void lv_free_core(void *p)
{
    heap_caps_free(p);
}

void lv_mem_monitor_core(lv_mem_monitor_t *mon_p)
{
    if (mon_p == NULL) {
        return;
    }
    multi_heap_info_t info;
    memset(&info, 0, sizeof(info));
    heap_caps_get_info(&info, MALLOC_CAP_SPIRAM);

    /* multi_heap_info_t 没有"总大小"字段，只有 free/allocated 两类统计，
       总大小用 free + allocated 近似（含块头开销，只用于日志显示）。 */
    const size_t total = info.total_free_bytes + info.total_allocated_bytes;
    const size_t largest = info.largest_free_block;

    mon_p->total_size = total;
    mon_p->free_cnt = info.free_blocks;
    mon_p->free_size = info.total_free_bytes;
    mon_p->free_biggest_size = largest;
    mon_p->used_cnt = info.allocated_blocks;
    mon_p->max_used = total > info.minimum_free_bytes ? total - info.minimum_free_bytes : 0;
    mon_p->used_pct = total ? (uint8_t)((total - info.total_free_bytes) * 100 / total) : 0;
    mon_p->frag_pct = info.total_free_bytes
                          ? (uint8_t)(100 - (largest * 100 / info.total_free_bytes))
                          : 0;
}

lv_result_t lv_mem_test_core(void)
{
    /* 堆完整性由 heap_caps_check_integrity 负责，这里不做重复检查 */
    return LV_RESULT_OK;
}

#endif /* LV_USE_STDLIB_MALLOC == LV_STDLIB_CUSTOM */

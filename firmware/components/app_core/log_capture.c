/**
 * @file log_capture.c
 * @brief 日志旁路：esp_log_set_vprintf → PSRAM 环形缓冲。
 */
#include "log_capture.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "sd_log.h"

static const char *TAG = "logcap";

static char           *s_ring  = NULL;
static size_t          s_cap   = 0;
static size_t          s_head  = 0;      /* 下一个写入位置 */
static size_t          s_used  = 0;      /* 已写入的有效字节数（<= cap） */
static volatile uint32_t s_total = 0;    /* 累计写入字节数（不回绕） */
static portMUX_TYPE    s_mux   = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t  s_orig  = NULL;

/** 单条日志最多抄多少字节（再长就截断；正常日志行远小于这个值）。 */
#define LOG_LINE_MAX 512

static void ring_put_locked(const char *data, size_t len)
{
    if (len > s_cap) {                  /* 单条比整个缓冲还长：只留尾部 */
        data += (len - s_cap);
        len = s_cap;
    }
    /* 拆成"到末尾"和"绕回开头"两段写 */
    size_t first = s_cap - s_head;
    if (first > len) {
        first = len;
    }
    memcpy(s_ring + s_head, data, first);
    if (len > first) {
        memcpy(s_ring, data + first, len - first);
    }
    s_head = (s_head + len) % s_cap;
    s_used += len;
    if (s_used > s_cap) {
        s_used = s_cap;
    }
    s_total += (uint32_t)len;
}

/**
 * @brief 日志钩子。
 *
 * ★ 必须能在任何上下文里跑：任务、定时器回调，甚至中断里打日志
 *   （Wi-Fi 驱动偶尔会这么干）。所以这里用 portMUX 自旋锁而不是互斥锁，
 *   vsnprintf 之外不做任何可能阻塞的事（不 malloc、不碰 Flash）。
 */
static int log_hook(const char *fmt, va_list ap)
{
    /* 中断上下文不分配 512B 栈缓冲、不碰 PSRAM 环形缓冲，仅转发原始输出 */
    if (!xPortInIsrContext() && s_ring != NULL && fmt != NULL) {
        char buf[LOG_LINE_MAX];
        va_list copy;
        va_copy(copy, ap);
        const int n = vsnprintf(buf, sizeof(buf), fmt, copy);
        va_end(copy);
        if (n > 0) {
            const size_t len = ((size_t)n < sizeof(buf)) ? (size_t)n : sizeof(buf) - 1;
            portENTER_CRITICAL_SAFE(&s_mux);
            ring_put_locked(buf, len);
            portEXIT_CRITICAL_SAFE(&s_mux);
            /* 旁路到 SD 卡：sd_log_feed 自己保证非阻塞/ISR 安全/暂停丢弃，
             * 所以可以在核心临界区之外直接调用。 */
            sd_log_feed(buf, len);
        }
    }
    /* 照常走原来的输出（串口），行为与没装钩子时一致 */
    return s_orig ? s_orig(fmt, ap) : 0;
}

esp_err_t log_capture_start(size_t ring_bytes)
{
    if (s_ring != NULL) {
        return ESP_OK;                  /* 幂等 */
    }
    if (ring_bytes < 1024) {
        ring_bytes = 1024;
    }

    /* 优先 PSRAM：这块缓冲常驻，占内部 RAM 不划算 */
    s_ring = heap_caps_malloc(ring_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_ring == NULL) {
        s_ring = heap_caps_malloc(ring_bytes, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (s_ring == NULL) {
        ESP_LOGE(TAG, "日志缓冲分配失败（%u 字节）", (unsigned)ring_bytes);
        return ESP_ERR_NO_MEM;
    }
    s_cap = ring_bytes;
    s_head = 0;
    s_used = 0;
    s_total = 0;

    s_orig = esp_log_set_vprintf(log_hook);
    ESP_LOGI(TAG, "日志捕获已启动：环形缓冲 %u 字节（网页 /api/logs 可看）",
             (unsigned)ring_bytes);
    return ESP_OK;
}

size_t log_capture_tail(char *out, size_t cap)
{
    if (out == NULL || cap < 2 || s_ring == NULL) {
        return 0;
    }

    size_t used = 0;
    size_t want = 0;
    portENTER_CRITICAL(&s_mux);
    used = s_used;
    want = (cap - 1 < used) ? (cap - 1) : used;
    if (want > 0) {
        /* 使用最多两段连续 memcpy 替代逐字节取模拷贝，大幅缩短关中断时间 */
        const size_t oldest = (s_head + s_cap - used) % s_cap;
        const size_t pos = (oldest + (used - want)) % s_cap;
        size_t first = s_cap - pos;
        if (first > want) {
            first = want;
        }
        memcpy(out, s_ring + pos, first);
        if (want > first) {
            memcpy(out + first, s_ring, want - first);
        }
    }
    portEXIT_CRITICAL(&s_mux);

    out[want] = '\0';

    /* 从第一个换行之后开始，避免网页里出现半行 */
    if (want < used) {                  /* 说明确实被截断过 */
        char *nl = memchr(out, '\n', want);
        if (nl != NULL && (size_t)(nl - out + 1) < want) {
            const size_t skip = (size_t)(nl - out) + 1;
            memmove(out, out + skip, want - skip + 1);
            want -= skip;
        }
    }
    return want;
}

uint32_t log_capture_total(void)
{
    return s_total;
}

/**
 * @file sd_log.c
 * @brief 运行日志落 SD 卡：8KB PSRAM 流缓冲 + 4KB 批写 + 2 份 256KB 轮转。
 *
 * 为什么要把日志写卡：
 *   网页 /api/logs 只有最近 16KB 且掉电即失；排查"半夜重启""白天偶发断网"
 *   这类问题需要跨重启的历史日志。SD 卡是最合适的落点。
 *
 * 关键约束（日志钩子的上下文非常敏感）：
 *   · sd_log_feed() 由 log_capture 的 vprintf 钩子在任意任务/中断里调用，
 *     所以它只做一次 xStreamBufferSend(…, 0)：不 malloc、不 fopen、不碰 Flash。
 *   · 中断上下文（xPortInIsrContext）直接返回；暂停期间直接丢弃。
 *   · sdlog 任务自己打的日志不会再入队，否则"写失败→告警→再写"会递归。
 *   · 每批写完立刻 fclose()，掉电后文件里是完整的行，最多丢当前未写的一批。
 */
#include "sd_log.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "bsp_sdcard.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

static const char *TAG = "sdlog";

#define SD_LOG_DIR              BSP_SDCARD_LOG_DIR
#define SD_LOG_PATH             SD_LOG_DIR "/app.log"
#define SD_LOG_PREV_PATH        SD_LOG_DIR "/app.1.log"

#define SD_LOG_STREAM_BYTES     (8 * 1024)      /* PSRAM 流缓冲 */
#define SD_LOG_CHUNK_BYTES      (4 * 1024)      /* 一次批量写的上限 */
#define SD_LOG_FILE_MAX         (256 * 1024)    /* 单文件上限，超过就轮转 */
#define SD_LOG_FLUSH_MIN_US     (1000 * 1000)   /* 两次 flush 至少间隔 1 秒 */
#define SD_LOG_WARN_MIN_US      (30 * 1000 * 1000)  /* 降级告警限频 30 秒 */
#define SD_LOG_TASK_STACK       6144            /* 放 PSRAM，给 FATFS/SDMMC 轮转留足余量 */
#define SD_LOG_TASK_PRIO        2

static StreamBufferHandle_t s_sb;               /* 由日志钩子写入 */
static TaskHandle_t         s_task;
static SemaphoreHandle_t    s_io_mux;           /* 写批/轮转/尾部读取互斥 */
static SemaphoreHandle_t    s_send_mux;         /* 序列化多写者入队，严禁在关中断临界区调 StreamBuffer API */
static volatile bool        s_started;          /* sd_log_start 只执行一次 */
static volatile bool        s_running;          /* 任务已创建且缓冲可用 */
static volatile bool        s_accepting;        /* 卡已挂载且 /sdcard/log 可写 */
static volatile bool        s_paused;           /* OTA 等场景暂停落盘 */
static int64_t              s_last_warn_us;

/** 限频告警：同一条路径最多 30 秒打一次，避免无卡时刷屏。 */
static void warn_throttled(const char *msg)
{
    const int64_t now = esp_timer_get_time();
    if (s_last_warn_us != 0 && (now - s_last_warn_us) < SD_LOG_WARN_MIN_US) {
        return;
    }
    s_last_warn_us = now;
    ESP_LOGW(TAG, "%s", msg);
}

/** 确保 /sdcard/log 存在（已存在不算错），成功返回 true。 */
static bool ensure_log_dir(void)
{
    if (!bsp_sdcard_is_mounted()) {
        return false;
    }
    /* 先补齐 /sdcard/{calendar,ota,data,log}：目录项丢失时（OTA 异常后见过）
     * 只补 log 目录会让 calendar/data 一直处于丢失状态。 */
    (void)bsp_sdcard_ensure_dirs();
    if (mkdir(SD_LOG_DIR, 0775) != 0 && errno != EEXIST) {
        char msg[96];
        (void)snprintf(msg, sizeof(msg), "创建 " SD_LOG_DIR " 失败: %s", strerror(errno));
        warn_throttled(msg);
        return false;
    }
    return true;
}

/**
 * @brief 写一批日志；需要时先做轮转。
 *
 * 轮转顺序：删 app.1.log → app.log 改名 app.1.log → 新建 app.log。
 * 任何一步失败都只告警（限频），不会崩溃；改名失败时退化为截断当前文件，
 * 保证文件不会无限增长。
 */
static void write_batch(const char *data, size_t len)
{
    bool truncate = false;
    uint64_t size = 0;

    struct stat st;
    if (stat(SD_LOG_PATH, &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
        size = (uint64_t)st.st_size;
    }

    if (size > SD_LOG_FILE_MAX) {
        /* 上次没轮转成功（比如掉电），这次直接重开 */
        truncate = true;
    } else if (size > 0 && (size + len) > SD_LOG_FILE_MAX) {
        (void)remove(SD_LOG_PREV_PATH);
        if (rename(SD_LOG_PATH, SD_LOG_PREV_PATH) == 0) {
            ESP_LOGI(TAG, "日志轮转: %s -> %s", SD_LOG_PATH, SD_LOG_PREV_PATH);
        } else {
            char msg[96];
            (void)snprintf(msg, sizeof(msg), "日志轮转失败: %s", strerror(errno));
            warn_throttled(msg);
            truncate = true;
        }
    }

    FILE *f = fopen(SD_LOG_PATH, truncate ? "wb" : "ab");
    if (f == NULL) {
        char msg[96];
        (void)snprintf(msg, sizeof(msg), "打开日志文件失败: %s", strerror(errno));
        warn_throttled(msg);
        /* 转成"不接受"状态：任务循环会走 ensure_log_dir() 的重试路径
         * （每 5 秒一次），目录项/文件被外部弄丢后能自愈。 */
        s_accepting = false;
        return;
    }

    const size_t n = fwrite(data, 1, len, f);
    if (n != len) {
        char msg[96];
        (void)snprintf(msg, sizeof(msg), "写入日志失败: %s", strerror(errno));
        warn_throttled(msg);
    }
    /* 每批都 fclose：这是"掉电后仍可读"的保证，代价只有每秒一次 open/close。 */
    if (fclose(f) != 0) {
        char msg[96];
        (void)snprintf(msg, sizeof(msg), "关闭日志文件失败: %s", strerror(errno));
        warn_throttled(msg);
    }
}

static void sdlog_task(void *arg)
{
    char *buf = (char *)arg;
    int64_t next_flush_us = 0;

    for (;;) {
        if (!s_accepting) {
            /* 无卡 / 目录创建失败：丢弃并限频告警，每 5 秒重试一次 */
            if (ensure_log_dir()) {
                s_accepting = true;
                ESP_LOGI(TAG, "SD 日志恢复写入 %s", SD_LOG_PATH);
            }
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        size_t got = xStreamBufferReceive(s_sb, buf, SD_LOG_CHUNK_BYTES,
                                          pdMS_TO_TICKS(1000));
        if (got == 0) {
            /* 空闲：顺手检查一次卡是否还在（拔卡后停止写入，避免报错刷屏） */
            if (!bsp_sdcard_is_mounted()) {
                s_accepting = false;
            }
            continue;
        }

        /* 把当前已经排队的数据一并取走，减少 open/close 次数 */
        while (got < SD_LOG_CHUNK_BYTES) {
            const size_t more = xStreamBufferReceive(s_sb, buf + got,
                                                     SD_LOG_CHUNK_BYTES - got, 0);
            if (more == 0) {
                break;
            }
            got += more;
        }

        /* 最多每 1 秒 flush 一次：未到时间就等一会儿（数据留在本批缓冲里） */
        const int64_t now = esp_timer_get_time();
        if (now < next_flush_us) {
            vTaskDelay(pdMS_TO_TICKS((uint32_t)((next_flush_us - now) / 1000) + 1));
        }

        /* 暂停状态与写批在同一把锁下判断：sd_log_pause() 取得锁后返回，
         * 就能保证此前进入 write_batch() 的写操作已经结束。 */
        if (s_io_mux != NULL && xSemaphoreTake(s_io_mux, portMAX_DELAY) == pdTRUE) {
            if (!s_paused && s_accepting) {
                write_batch(buf, got);
            }
            xSemaphoreGive(s_io_mux);
        }
        next_flush_us = esp_timer_get_time() + SD_LOG_FLUSH_MIN_US;
    }
}

void sd_log_start(void)
{
    if (s_started) {
        return;                         /* 幂等 */
    }
    s_started = true;

    s_io_mux = xSemaphoreCreateMutex();
    s_send_mux = xSemaphoreCreateMutex();
    if (s_io_mux == NULL || s_send_mux == NULL) {
        if (s_io_mux != NULL) {
            vSemaphoreDelete(s_io_mux);
            s_io_mux = NULL;
        }
        if (s_send_mux != NULL) {
            vSemaphoreDelete(s_send_mux);
            s_send_mux = NULL;
        }
        ESP_LOGE(TAG, "互斥锁创建失败，SD 日志停用");
        return;
    }

    if (ensure_log_dir()) {
        s_accepting = true;
    } else {
        ESP_LOGW(TAG, "SD 卡未挂载或目录不可用：运行日志暂不落盘（只保留内存环形缓冲）");
    }

    char *buf = heap_caps_malloc(SD_LOG_CHUNK_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (buf == NULL) {
        buf = heap_caps_malloc(SD_LOG_CHUNK_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (buf == NULL) {
        ESP_LOGE(TAG, "写缓冲分配失败（%d 字节），SD 日志停用", SD_LOG_CHUNK_BYTES);
        return;
    }

    s_sb = xStreamBufferCreateWithCaps(SD_LOG_STREAM_BYTES, 1,
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_sb == NULL) {
        ESP_LOGW(TAG, "PSRAM 流缓冲分配失败，改用内部 RAM");
        s_sb = xStreamBufferCreateWithCaps(SD_LOG_STREAM_BYTES, 1,
                                           MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (s_sb == NULL) {
        heap_caps_free(buf);
        ESP_LOGE(TAG, "流缓冲分配失败（%d 字节），SD 日志停用", SD_LOG_STREAM_BYTES);
        return;
    }

    BaseType_t ok = xTaskCreateWithCaps(sdlog_task, "sdlog", SD_LOG_TASK_STACK,
                                        buf, SD_LOG_TASK_PRIO, &s_task,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        ESP_LOGW(TAG, "PSRAM 栈创建 sdlog 任务失败，改用内部 RAM 栈");
        ok = xTaskCreate(sdlog_task, "sdlog", SD_LOG_TASK_STACK, buf,
                         SD_LOG_TASK_PRIO, &s_task);
    }
    if (ok != pdPASS) {
        /* 此时 s_running 仍为 false，不会有任何写者访问 s_sb，可安全释放 */
        vStreamBufferDeleteWithCaps(s_sb);
        s_sb = NULL;
        heap_caps_free(buf);
        ESP_LOGE(TAG, "sdlog 任务创建失败，SD 日志停用");
        return;
    }
    s_running = true;

    if (s_accepting) {
        ESP_LOGI(TAG, "运行日志落盘已启动: %s（流缓冲 %d B，单文件上限 %d KB，"
                      "轮转保留 2 份，最多每 1 秒 flush 一次）",
                 SD_LOG_PATH, SD_LOG_STREAM_BYTES, SD_LOG_FILE_MAX / 1024);
    }
}

void sd_log_pause(void)
{
    s_paused = true;
    if (s_io_mux != NULL) {
        /* 等待已经取得 I/O 锁的写批结束；此后的写批会在锁内看到 paused。 */
        if (xSemaphoreTake(s_io_mux, portMAX_DELAY) == pdTRUE) {
            xSemaphoreGive(s_io_mux);
        }
    }
}

void sd_log_resume(void)
{
    s_paused = false;
}

bool sd_log_is_running(void)
{
    return s_running;
}

esp_err_t sd_log_read_tail(char *out, size_t cap, size_t tail, size_t *out_len)
{
    if (out == NULL || cap == 0 || out_len == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_len = 0;
    if (!bsp_sdcard_is_mounted()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_io_mux == NULL || xSemaphoreTake(s_io_mux, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_err_t err = ESP_OK;
    FILE *f = fopen(SD_LOG_PATH, "rb");
    if (f == NULL) {
        err = ESP_ERR_NOT_FOUND;
        goto done;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        err = ESP_FAIL;
        goto done;
    }
    const long size = ftell(f);
    if (size < 0) {
        err = ESP_FAIL;
        goto done;
    }
    const size_t want = ((unsigned long)size < tail) ? (size_t)size : tail;
    if (want >= cap || fseek(f, size - (long)want, SEEK_SET) != 0) {
        err = ESP_ERR_INVALID_SIZE;
        goto done;
    }
    const size_t n = fread(out, 1, want, f);
    if (n != want || ferror(f)) {
        err = ESP_FAIL;
        goto done;
    }
    out[n] = '\0';
    *out_len = n;

done:
    if (f != NULL && fclose(f) != 0 && err == ESP_OK) {
        out[0] = '\0';
        *out_len = 0;
        err = ESP_FAIL;
    }
    xSemaphoreGive(s_io_mux);
    return err;
}

void sd_log_feed(const char *line, size_t len)
{
    if (line == NULL || len == 0) {
        return;
    }
    /* 中断或调度器挂起上下文绝对不能碰 FreeRTOS 互斥锁/流缓冲 */
    if (xPortInIsrContext() || xTaskGetSchedulerState() != taskSCHEDULER_RUNNING) {
        return;
    }
    if (s_send_mux == NULL || s_sb == NULL || !s_running || !s_accepting || s_paused) {
        return;
    }
    /* 任务自己的日志不再入队：否则"写失败 → ESP_LOGW → 再入队"会自我递归 */
    if (s_task != NULL && xTaskGetCurrentTaskHandle() == s_task) {
        return;
    }
    if (len > SD_LOG_CHUNK_BYTES) {
        line += (len - SD_LOG_CHUNK_BYTES);     /* 只留尾部，和环形缓冲一致 */
        len = SD_LOG_CHUNK_BYTES;
    }
    /* FreeRTOS StreamBuffer 只支持单写者：用零超时互斥锁序列化，绝不在关中断
     * 临界区内调用 xStreamBufferSend()（后者会拷贝 PSRAM 并触发 xTaskNotify）。 */
    if (xSemaphoreTake(s_send_mux, 0) != pdTRUE) {
        return;
    }
    if (s_sb != NULL && s_running && !s_paused) {
        (void)xStreamBufferSend(s_sb, line, len, 0);
    }
    xSemaphoreGive(s_send_mux);
}

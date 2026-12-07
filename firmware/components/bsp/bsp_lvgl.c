/**
 * @file bsp_lvgl.c
 * @brief LVGL v9 在 RLCD 上的移植层 —— 与微雪官方 09_LVGL_V9_Test 同一条链路。
 *
 * ==========================================================================
 * 数据流（与官方 main.cpp 的 Lvgl_FlushCallback 一一对应）
 * ==========================================================================
 *
 *   LVGL 绘制缓冲（RGB565，2 x 400x300x2 = 2 x 240KB，PSRAM，FULL 模式）
 *        │  flush_cb
 *        ▼
 *   逐像素读 RGB565 → 与 0x8000 比较 → 黑/白
 *        │
 *        ▼
 *   bsp_display_put_pixel()  →  1bpp 面板帧缓冲（15000 字节）
 *        │
 *        ▼
 *   bsp_display_flush()      →  2Ah/2Bh 窗口 + 2Ch + 整帧 SPI
 *
 * 为什么用 RGB565 而不是 L8（这是本次重构的关键改动）：
 *   官方示例用 RGB565 + FULL，是同一块面板上"确认能正常显示文字"的配置。
 *   L8 是 LVGL 里的小众格式，本工程此前用它，恰好也是"文字花屏"排查期间
 *   最难排除的变量之一。与权威配置对齐，比省 120KB 内存重要得多。
 *
 * 为什么用 FULL 而不是 PARTIAL：
 *   官方 `lv_display_set_buffers(..., LV_DISPLAY_RENDER_MODE_FULL)`。
 *   FULL 下 flush 回调拿到的永远是一整屏，行距恒等于屏幕宽度，
 *   没有分块带来的行距/原点歧义，也不会出现半帧撕裂。
 *   代价是两个缓冲都要 ≥ 整屏字节数（lv_display_set_buffers 会断言）。
 *
 * 线程模型：
 *   LVGL 本身配置为单线程（LV_OS_NONE），所有 LVGL 调用都必须先取得
 *   bsp_lvgl_lock()。渲染任务在核 1，业务任务在核 0。
 */

#include "bsp_lvgl.h"

#include <string.h>

#include "bsp_display.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "lvgl.h"

static const char *TAG = "lvgl_port";

/* ==========================================================================
 * 配置常量
 * ========================================================================== */

/* 绘制缓冲格式：RGB565，每像素 2 字节（与官方一致） */
#define DRAW_BUF_PX_BYTES   2

/* ★ PARTIAL 渲染模式：缓冲只保留 DRAW_BUF_LINES 行，LVGL 只画脏区。
 *   FULL 模式（两块 240KB 全屏缓冲）实测每帧要 105ms —— 因为每次都要
 *   把 400x300 整屏重画进 PSRAM，哪怕只改了一个数字。
 *   40 行 = 32000 字节/块，两块 64KB，默认放 PSRAM，
 *   给音频、BLE 与网络保留内部 RAM。LVGL 要求至少 ~1/10 屏，40 行正好。 */
#define DRAW_BUF_LINES      40
#define DRAW_BUF_BYTES      (RLCD_W * DRAW_BUF_LINES * DRAW_BUF_PX_BYTES)   /* 32000 */

/* LVGL 的绘制缓冲必须是 lv_color_t 数组；LV_COLOR_DEPTH=8 时它是 1 字节，
 * 所以这里按字节分配后再交给 lv_display_set_buffers（它只关心字节数）。 */

static SemaphoreHandle_t s_mux = NULL;
static lv_display_t *s_disp = NULL;
static TaskHandle_t s_task = NULL;
static volatile uint32_t s_last_flush_us = 0;
static volatile uint32_t s_call_cnt;      /* handler 调用总次数（含空转） */
static volatile uint32_t s_call_us;       /* handler 累计耗时（含空转） */
static bool s_create_task = true;

/* ==========================================================================
 * 锁
 * ========================================================================== */
bool bsp_lvgl_lock(int timeout_ms)
{
    if (s_mux == NULL) {
        return false;
    }
    const TickType_t ticks = (timeout_ms < 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTakeRecursive(s_mux, ticks) == pdTRUE;
}

void bsp_lvgl_unlock(void)
{
    if (s_mux) {
        xSemaphoreGiveRecursive(s_mux);
    }
}

/* ==========================================================================
 * 刷新回调
 *
 * ★ 判据与官方完全一致：
 *       uint16_t v = color_map[2*i] | (color_map[2*i+1] << 8);   // 小端
 *       color = (v < 0x7fff) ? ColorBlack : ColorWhite;
 *   由于 RGB565 的黑是 0x0000、白是 0xFFFF，`v < 0x7fff` 等价于
 *   "高字节 < 0x80"。用 0x8000 作门槛（官方写的 0x7fff 会在 0x7fff
 *   这一个值上判成白，本工程取 0x8000 使判据严格是"前半为黑"）。
 *
 * ★ 行距：FULL 模式下 px_map 的每行宽度恒为屏幕宽度；即便退化成
 *   PARTIAL，LVGL v9 也保证 px_map 按 area 宽度紧凑排列。
 *   这里两种模式都用 `(y - area->y1) * w` 定位，是安全的。
 * ========================================================================== */
static void lvgl_flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    const int32_t w = area->x2 - area->x1 + 1;
    const int64_t t0 = esp_timer_get_time();

    /* ★ 按**奇数起、成对取**遍历：面板帧缓冲的一个字节正好覆盖屏幕的
     *   偶数 x 与 x+1 两个像素，因此从偶数 x 出发成对处理时，两个像素
     *   必定落在同一个字节里，每对只需算一次字节下标。
     *
     *   本次区域若从奇数 x 开始（PARTIAL 模式下可能出现），就先把那一个
     *   像素单独处理掉 —— 每行最多一次，代价可忽略。
     *
     *   ⚠ 循环上界用 `x + 1 <= area->x2` 而不是 `x <= area->x2`：
     *     后者在 w 为偶数时会让最后一次迭代去读 row[o+2]/row[o+3]，
     *     越过缓冲区末尾 2 字节。FULL 模式下 w 恒为 400（偶数），
     *     所以这个边界是**必然**会踩到的，不是理论问题。 */
    for (int32_t y = area->y1; y <= area->y2; y++) {
        const uint8_t *row = px_map + (size_t)(y - area->y1) * (size_t)w * DRAW_BUF_PX_BYTES;
        int32_t x = area->x1;

        if (x & 1) {
            const size_t o = (size_t)(x - area->x1) * DRAW_BUF_PX_BYTES;
            const uint16_t v = (uint16_t)(row[o] | (row[o + 1] << 8));
            bsp_display_put_pixel(x, y, v < 0x8000);
            x++;
        }

        for (; x + 1 <= area->x2; x += 2) {
            const size_t o = (size_t)(x - area->x1) * DRAW_BUF_PX_BYTES;
            const uint16_t v0 = (uint16_t)(row[o] | (row[o + 1] << 8));
            const uint16_t v1 = (uint16_t)(row[o + 2] | (row[o + 3] << 8));

            bsp_display_put_pixel(x, y, v0 < 0x8000);
            bsp_display_put_pixel(x + 1, y, v1 < 0x8000);
        }

        if (x <= area->x2) {   /* 只剩最后一列（奇数宽度的区域） */
            const size_t o = (size_t)(x - area->x1) * DRAW_BUF_PX_BYTES;
            const uint16_t v = (uint16_t)(row[o] | (row[o + 1] << 8));
            bsp_display_put_pixel(x, y, v < 0x8000);
        }
    }

    if (lv_display_flush_is_last(disp)) {
        const esp_err_t err = bsp_display_flush(1000);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "面板刷新失败: %s", esp_err_to_name(err));
        }
        s_last_flush_us = (uint32_t)(esp_timer_get_time() - t0);
    }

    lv_display_flush_ready(disp);
}

/* ==========================================================================
 * 渲染任务
 * ========================================================================== */
/* 上一趟 lv_timer_handler() 是否真的画了东西（耗时 ≥1ms） */
static bool s_last_call_rendered;

/* 渲染统计：只记"真的画了"的帧（耗时 ≥1ms），空转唤醒不计 */
static volatile uint32_t s_render_cnt;
static volatile uint32_t s_render_us;

/** "现在是否处于活动窗口"的判据，由 app_core 注册（bsp 不反向依赖 app_core）；
 *  放在 CONFIG_PM_ENABLE 外以保证关掉 PM 时空闲钳制仍能正常编译。 */
static bool (*s_pm_is_active_cb)(void);

#if CONFIG_PM_ENABLE
#include "esp_pm.h"
/* 渲染期间持 CPU 最高频锁：ESP-IDF 的 DFS 不看负载只看锁，
 * 不持锁的话 LVGL 会一直跑在 80 MHz（整屏绘制 199ms → 约 600ms）。
 * 带滞回：一次调用真的画了东西（≥1ms）就继续持锁，遇到一次空转再放掉，
 * 避免每秒 30 次空转唤醒都把频率拉到 240。 */
static esp_pm_lock_handle_t s_pm_cpu_lock;
static volatile bool s_pm_lock_enabled = true;   /* 排障开关，默认开 */
#endif

static void lvgl_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "LVGL 渲染任务启动于核 %d", xPortGetCoreID());

    for (;;) {
        uint32_t delay_ms = BSP_LVGL_TASK_MAX_DELAY;

        /* 用"上次调用到现在"的流逝时间补 LVGL tick，保留亚毫秒余数防慢漂。 */
        {
            const int64_t now_us = esp_timer_get_time();
            static int64_t last_us;
            if (last_us == 0) {
                last_us = now_us;
            } else {
                const uint32_t elapsed_ms = (uint32_t)((now_us - last_us) / 1000);
                if (elapsed_ms > 0) {
                    lv_tick_inc(elapsed_ms);
                    last_us += (int64_t)elapsed_ms * 1000LL;
                }
            }
        }

        if (bsp_lvgl_lock(-1)) {
#if CONFIG_PM_ENABLE
            /* 只在"活动窗口"内持 CPU 高频锁：窗口由按键/网页/定时刷新打开。
             * 空闲时窗口关闭 —— 每秒一次的"读秒重绘"就跑在 80MHz（约 18ms），
             * 不必为它把整片 CPU 拉到 240。 */
            const bool want_fast = s_pm_lock_enabled &&
                        (s_pm_is_active_cb == NULL || s_pm_is_active_cb());
            if (s_pm_cpu_lock != NULL && want_fast) {
                (void)esp_pm_lock_acquire(s_pm_cpu_lock);
            }
#endif
            const int64_t t0 = esp_timer_get_time();
            delay_ms = lv_timer_handler();
            const uint32_t dt = (uint32_t)(esp_timer_get_time() - t0);
            s_call_us += dt;
            s_call_cnt++;
            s_last_call_rendered = (dt >= 1000);
            if (s_last_call_rendered) {
                s_render_us += dt;
                s_render_cnt++;
            }
#if CONFIG_PM_ENABLE
            if (s_pm_cpu_lock != NULL && want_fast) {
                (void)esp_pm_lock_release(s_pm_cpu_lock);
            }
#endif
            bsp_lvgl_unlock();
        }

        if (delay_ms > BSP_LVGL_TASK_MAX_DELAY) {
            delay_ms = BSP_LVGL_TASK_MAX_DELAY;
        } else if (delay_ms < BSP_LVGL_TASK_MIN_DELAY) {
            delay_ms = BSP_LVGL_TASK_MIN_DELAY;
        }

        /* 空转钳制：这一趟没画东西时至少睡 BSP_LVGL_IDLE_DELAY_MS。
         * LVGL 的刷新定时器默认 33ms 一跳，实测每趟空转要 8ms（布局/定时器扫描），
         * 24 趟/秒就是 200ms/s —— 把核 1 的占用撑到 28%，DFS 因此降不下来。
         * 有内容要画的那一趟 dt>=1ms，不会走这里，所以不影响响应。 */
        /* 空闲钳制分两档：
         *   · 有活动窗口（按键/网页/开机）→ 40ms，保证交互跟手；
         *   · 完全空闲 → 400ms，把每秒 25 次的空转唤醒压到 2.5 次。 */
        const bool active = (s_pm_is_active_cb != NULL) && s_pm_is_active_cb();
        const uint32_t idle_delay = active ? 40u : BSP_LVGL_IDLE_DELAY_MS;
        if (!s_last_call_rendered && delay_ms < (int)idle_delay) {
            delay_ms = (int)idle_delay;
        }
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }

    /* 上面是死循环，永远到不了这里。一旦到达，说明循环被意外跳出 ——
       任务函数返回会让 FreeRTOS 走 "should not return" 分支并 abort，
       且崩溃点会落在 FreeRTOS 内部，极难反查。 */
    ESP_LOGE(TAG, "渲染循环意外退出！栈余量=%u 字",
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
}

void bsp_lvgl_set_activity_probe(bool (*is_active)(void))
{
    s_pm_is_active_cb = is_active;
}

void bsp_lvgl_set_pm_lock(bool on)
{
#if CONFIG_PM_ENABLE
    s_pm_lock_enabled = on;
#else
    (void)on;
#endif
}

bool bsp_lvgl_pm_lock_enabled(void)
{
#if CONFIG_PM_ENABLE
    return s_pm_lock_enabled;
#else
    return false;
#endif
}

void bsp_lvgl_get_call_stats(uint32_t *count, uint32_t *total_us)
{
    if (count != NULL) {
        *count = s_call_cnt;
    }
    if (total_us != NULL) {
        *total_us = s_call_us;
    }
}

void bsp_lvgl_get_render_stats(uint32_t *count, uint32_t *total_us)
{
    if (count != NULL) {
        *count = s_render_cnt;
    }
    if (total_us != NULL) {
        *total_us = s_render_us;
    }
}

void bsp_lvgl_invalidate_all(void)
{
    if (bsp_lvgl_lock(100)) {
        lv_obj_invalidate(lv_screen_active());
        bsp_lvgl_unlock();
    }
}

uint32_t bsp_lvgl_last_flush_us(void)
{
    return s_last_flush_us;
}

/* ==========================================================================
 * 绘制缓冲分配
 *
 * 优先 PSRAM 双缓冲；失败则逐级退化，每一步都有日志 —— 这类"分配到了
 * 哪里、退化到几缓冲"的信息在排查显示问题时非常关键。
 * ========================================================================== */
static uint8_t *alloc_draw_buf(const uint32_t caps)
{
    uint8_t *p = (uint8_t *)heap_caps_malloc(DRAW_BUF_BYTES, caps);
    if (p == NULL) {
        ESP_LOGW(TAG, "绘制缓冲分配失败 (cap=0x%x, %d 字节)", (unsigned)caps, DRAW_BUF_BYTES);
    }
    return p;
}

/* ==========================================================================
 * 初始化
 * ========================================================================== */
esp_err_t bsp_lvgl_init_core(void)
{
    if (s_disp != NULL) {
        return ESP_OK;
    }

    ESP_LOGI(TAG, "(1) 创建递归互斥锁 ...");
    s_mux = xSemaphoreCreateRecursiveMutex();
    ESP_RETURN_ON_FALSE(s_mux != NULL, ESP_ERR_NO_MEM, TAG, "创建互斥锁失败");

    ESP_LOGI(TAG, "(2) lv_init() ...");
    lv_init();

    ESP_LOGI(TAG, "(3) lv_display_create(%d, %d) ...", RLCD_W, RLCD_H);
    s_disp = lv_display_create(RLCD_W, RLCD_H);
    ESP_RETURN_ON_FALSE(s_disp != NULL, ESP_ERR_NO_MEM, TAG, "lv_display_create 失败");

#ifdef APP_LVGL_BUF_INTERNAL
    /* 仅用于显示性能对照；音频、BLE 与网络同时运行时不要开启。 */
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    ESP_LOGW(TAG, "APP_LVGL_BUF_INTERNAL 已定义 → 绘制缓冲使用内部 RAM");
#else
    /* 绘制缓冲不参与 SPI DMA，放 PSRAM 可为音频、BLE 与网络保留内部 RAM。 */
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
#endif

    ESP_LOGI(TAG, "(4) 分配绘制缓冲 %d 字节 x2（RGB565, PARTIAL, %d 行）...",
             DRAW_BUF_BYTES, DRAW_BUF_LINES);
    uint8_t *buf1 = alloc_draw_buf(caps);
    uint8_t *buf2 = alloc_draw_buf(caps);
    if (buf1 == NULL || buf2 == NULL) {
        /* 退化成单缓冲：能跑，但刷新会有撕裂感 */
        ESP_LOGW(TAG, "双缓冲分配失败，退化为单缓冲");
        if (buf2) { heap_caps_free(buf2); buf2 = NULL; }
        if (buf1 == NULL) {
            buf1 = alloc_draw_buf(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        }
        if (buf1 == NULL) {
            buf1 = alloc_draw_buf(MALLOC_CAP_8BIT);
        }
        ESP_RETURN_ON_FALSE(buf1 != NULL, ESP_ERR_NO_MEM, TAG, "绘制缓冲分配失败");
    }
    ESP_LOGI(TAG, "(4) buf1=%p buf2=%p", buf1, buf2);

    ESP_LOGI(TAG, "(5) 注册显示驱动 ...");
    /* ★ 必须显式设置颜色格式：官方示例用 RGB565，本工程与之一致。
       LV_COLOR_DEPTH 只影响 lv_color_t 的大小与默认值，
       显示缓冲的实际格式由这里决定。 */
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_RGB565);
    /* PARTIAL：只渲染脏区。flush 回调仍然把像素写进同一块 1bpp 帧缓冲，
       所以面板那侧的行为完全不变（暂时仍是整帧发送，窗口写是下一步）。 */
    lv_display_set_buffers(s_disp, buf1, buf2, DRAW_BUF_BYTES, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(s_disp, lvgl_flush_cb);
    lv_display_set_default(s_disp);
    ESP_LOGI(TAG, "(5) OK (RGB565, PARTIAL %d 行, %s)", DRAW_BUF_LINES,
#ifdef LV_COLOR_16_SWAP
             "LV_COLOR_16_SWAP=1"
#else
             "小端 RGB565"
#endif
             );
    return ESP_OK;
}

esp_err_t bsp_lvgl_init(void)
{
    ESP_LOGI(TAG, "[a] LVGL 核心初始化");
    ESP_RETURN_ON_ERROR(bsp_lvgl_init_core(), TAG, "lvgl core");

    /* 心跳定时器已取消：tick 由渲染任务按流逝时间补（见 lvgl_task）。
     * 目的：系统里不再有 10ms 周期的 esp_timer，light-sleep 才有可能进入。 */
    ESP_LOGI(TAG, "[b] 心跳：由渲染任务补 tick（无周期定时器）");

    ESP_LOGI(TAG, "[c] 渲染任务");
    if (!s_create_task) {
        ESP_LOGW(TAG, "[c] 按调用方的要求跳过（LVGL 不会自动重绘）");
        return ESP_OK;
    }
    /* ★ 渲染任务的 32KB 栈放 PSRAM：内部 RAM 起来 WiFi+BLE 后只剩 10KB 量级，
       这 32KB 是内部 RAM 的大头（实测把剩余内部 RAM 从 60KB 压到 29KB）。
       LVGL 的绘制缓冲本来就在 PSRAM，栈一起放过去不影响正确性。
       需要 CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=y（本工程已开）。 */
#if CONFIG_PM_ENABLE
    /* 锁要在渲染任务起来之前建好 */
    const esp_err_t pm_err = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "lvgl", &s_pm_cpu_lock);
    if (pm_err != ESP_OK) {
        ESP_LOGW(TAG, "创建 PM 锁失败（渲染不会被拉到最高频）: %s", esp_err_to_name(pm_err));
        s_pm_cpu_lock = NULL;
    }
#endif

    BaseType_t rc = xTaskCreatePinnedToCoreWithCaps(lvgl_task, "lvgl", BSP_LVGL_TASK_STACK, NULL,
                                                    BSP_LVGL_TASK_PRIO, &s_task, BSP_LVGL_TASK_CORE,
                                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (rc != pdPASS) {
        rc = xTaskCreatePinnedToCore(lvgl_task, "lvgl", BSP_LVGL_TASK_STACK, NULL,
                                     BSP_LVGL_TASK_PRIO, &s_task, BSP_LVGL_TASK_CORE);
    }
    if (rc != pdPASS) {
        ESP_LOGE(TAG, "创建渲染任务失败");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "[c] OK (核 %d, 优先级 %d, 栈 %d B, handle=%p)",
             BSP_LVGL_TASK_CORE, BSP_LVGL_TASK_PRIO, BSP_LVGL_TASK_STACK, s_task);

    ESP_LOGI(TAG, "LVGL %d.%d.%d 就绪: %dx%d",
             LVGL_VERSION_MAJOR, LVGL_VERSION_MINOR, LVGL_VERSION_PATCH, RLCD_W, RLCD_H);
    return ESP_OK;
}

void bsp_lvgl_set_create_task(bool enable)
{
    s_create_task = enable;
}

bool bsp_lvgl_task_running(void)
{
    return s_task != NULL;
}

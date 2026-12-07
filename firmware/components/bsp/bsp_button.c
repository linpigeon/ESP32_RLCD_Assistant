/**
 * @file bsp_button.c
 * @brief 按键扫描（软件消抖 + 单击/双击/长按识别）。
 *
 * 实现说明：
 *   用 5ms 周期的 FreeRTOS 任务轮询，而不是 GPIO 中断 —— 按键只有两枚，
 *   轮询开销可忽略，却省掉了中断里做去抖的状态机复杂度；
 *   且 RLCD 的刷新本身是低频事件，不存在"响应要快"的压力。
 *
 * 状态机（每个按键独立）：
 *   IDLE ──按下──> DEBOUNCE ──稳定按下──> PRESSED
 *     PRESSED ──长按阈值──> 触发 LONG_PRESS（只触发一次）
 *     PRESSED ──释放──> WAIT_DOUBLE ──双击窗口内再按──> 触发 DOUBLE_CLICK
 *                                    └─ 窗口超时 ─────> 触发 CLICK
 *
 * ★ 每次"按下序列"最多只出**一个**语义事件：
 *   双击的第二下按下时 already_fired 置位，释放后直接回 IDLE，
 *   不会再补一个 CLICK —— 否则双击会变成"DOUBLE_CLICK + CLICK"，
 *   上层（翻页 + 换天）就会同时生效。
 */

#include "bsp_button.h"

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "button";

#define SCAN_PERIOD_MS       5
#define DEBOUNCE_MS          30     /* 稳定按下所需时间 */
#define LONG_PRESS_MS        900    /* 长按判定 */
#define DOUBLE_CLICK_GAP_MS  320    /* 双击间隔窗口 */

typedef enum {
    ST_IDLE = 0,
    ST_DEBOUNCE,
    ST_PRESSED,
    ST_RELEASE_DEBOUNCE,
    ST_WAIT_DOUBLE,
    ST_DOUBLE_DEBOUNCE,
} btn_state_t;

typedef struct {
    int pin;
    bool active_low;
    btn_state_t state;
    int stable_ms;         /* 当前状态已持续的毫秒数 */
    int wait_ms;           /* 双击窗口已消耗毫秒数（含二次按下消抖） */
    bool long_fired;       /* 本次按下已出过 LONG_PRESS */
    bool double_fired;     /* 本次按下序列已出过 DOUBLE_CLICK */
} btn_ctx_t;

static btn_ctx_t s_btn[BSP_BTN_COUNT] = {
    [BSP_BTN_KEY]  = { .pin = BSP_BTN_KEY_PIN,  .active_low = true },
    [BSP_BTN_BOOT] = { .pin = BSP_BTN_BOOT_PIN, .active_low = true },
};

static bsp_btn_cb_t s_cb = NULL;
static void *s_user = NULL;
static TaskHandle_t s_task = NULL;

static inline bool btn_raw_pressed(const btn_ctx_t *b)
{
    const int lvl = gpio_get_level((gpio_num_t)b->pin);
    return b->active_low ? (lvl == 0) : (lvl != 0);
}

bool bsp_button_is_pressed(bsp_btn_id_t id)
{
    if (id >= BSP_BTN_COUNT) {
        return false;
    }
    return btn_raw_pressed(&s_btn[id]);
}

static void emit(bsp_btn_id_t id, bsp_btn_event_t evt)
{
    if (s_cb) {
        s_cb(id, evt, s_user);
    }
}

/* -------------------------------------------------------------------------- */
static void button_task(void *arg)
{
    (void)arg;
    const TickType_t period = pdMS_TO_TICKS(SCAN_PERIOD_MS);

    for (;;) {
        for (int i = 0; i < BSP_BTN_COUNT; i++) {
            btn_ctx_t *b = &s_btn[i];
            const bool down = btn_raw_pressed(b);

            switch (b->state) {
            case ST_IDLE:
                if (down) {
                    b->state = ST_DEBOUNCE;
                    b->stable_ms = SCAN_PERIOD_MS;
                }
                break;

            case ST_DEBOUNCE:
                if (!down) {
                    b->state = ST_IDLE;
                    b->stable_ms = 0;
                } else {
                    b->stable_ms += SCAN_PERIOD_MS;
                    if (b->stable_ms >= DEBOUNCE_MS) {
                        b->state = ST_PRESSED;
                        b->stable_ms = 0;
                        b->long_fired = false;
                    }
                }
                break;

            case ST_PRESSED:
                if (down) {
                    b->stable_ms += SCAN_PERIOD_MS;
                    if (!b->long_fired && b->stable_ms >= LONG_PRESS_MS) {
                        b->long_fired = true;
                        emit((bsp_btn_id_t)i, BSP_BTN_EVT_LONG_PRESS);
                    }
                } else {
                    b->state = ST_RELEASE_DEBOUNCE;
                    b->wait_ms = SCAN_PERIOD_MS;
                }
                break;

            case ST_RELEASE_DEBOUNCE:
                if (down) {
                    /* 释放抖动：回到 PRESSED 继续计时 */
                    b->state = ST_PRESSED;
                    b->stable_ms += b->wait_ms + SCAN_PERIOD_MS;
                } else {
                    b->wait_ms += SCAN_PERIOD_MS;
                    if (b->wait_ms >= DEBOUNCE_MS) {
                        emit((bsp_btn_id_t)i, BSP_BTN_EVT_RELEASE);
                        if (b->long_fired || b->double_fired) {
                            b->state = ST_IDLE;
                            b->stable_ms = 0;
                            b->double_fired = false;
                        } else {
                            b->state = ST_WAIT_DOUBLE;
                            b->wait_ms = 0;
                        }
                    }
                }
                break;

            case ST_WAIT_DOUBLE:
                if (down) {
                    b->state = ST_DOUBLE_DEBOUNCE;
                    b->stable_ms = SCAN_PERIOD_MS;
                } else {
                    b->wait_ms += SCAN_PERIOD_MS;
                    if (b->wait_ms >= DOUBLE_CLICK_GAP_MS) {
                        emit((bsp_btn_id_t)i, BSP_BTN_EVT_CLICK);
                        b->state = ST_IDLE;
                        b->stable_ms = 0;
                        b->wait_ms = 0;
                    }
                }
                break;

            case ST_DOUBLE_DEBOUNCE:
                b->wait_ms += SCAN_PERIOD_MS;
                if (!down) {
                    b->state = ST_WAIT_DOUBLE;
                    b->stable_ms = 0;
                } else {
                    b->stable_ms += SCAN_PERIOD_MS;
                    if (b->stable_ms >= DEBOUNCE_MS) {
                        emit((bsp_btn_id_t)i, BSP_BTN_EVT_DOUBLE_CLICK);
                        b->state = ST_PRESSED;
                        b->stable_ms = 0;
                        b->wait_ms = 0;
                        b->long_fired = false;
                        b->double_fired = true;     /* 释放后别再补 CLICK */
                    }
                }
                break;
            }
        }
        vTaskDelay(period);
    }
}

esp_err_t bsp_button_init(bsp_btn_cb_t cb, void *user)
{
    if (s_task != NULL) {
        return ESP_OK;
    }

    s_cb = cb;
    s_user = user;

    uint64_t mask = 0;
    for (int i = 0; i < BSP_BTN_COUNT; i++) {
        mask |= (1ULL << s_btn[i].pin);
    }

    const gpio_config_t cfg = {
        .pin_bit_mask = mask,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&cfg), TAG, "gpio_config");

    /* 让电平稳定后再启动状态机 */
    vTaskDelay(pdMS_TO_TICKS(20));

    /* 栈给足 4KB：状态机本身很小，但回调可能调用 LVGL 相关接口，
       栈不足会踩坏返回地址，崩溃点会跑到完全无关的位置。 */
    if (xTaskCreate(button_task, "btn_scan", 4096, NULL, 4, &s_task) != pdPASS) {
        ESP_LOGE(TAG, "创建按键任务失败");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "按键就绪: KEY=GPIO%d BOOT=GPIO%d (低电平有效)", BSP_BTN_KEY_PIN, BSP_BTN_BOOT_PIN);
    return ESP_OK;
}

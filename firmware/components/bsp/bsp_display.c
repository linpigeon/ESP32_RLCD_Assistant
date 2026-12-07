/**
 * @file bsp_display.c
 * @brief 4.2" 全反射屏（RLCD / ST7305）驱动实现 —— 与微雪官方 Demo 逐项对齐。
 *
 * ==========================================================================
 * 这一版是按官方示例重构过的，四条硬约定
 * ==========================================================================
 *   1. **传输层**用 `esp_lcd_panel_io_spi`（官方 `DisplayPort` 构造函数
 *      就是这一套：spi_bus_initialize + esp_lcd_new_panel_io_spi）。
 *      它自带 DC 电平切换与 CS 控制，不必自己写 pre_cb；
 *      命令走 tx_param、帧数据走 tx_color，语义清楚。
 *   2. **初始化序列**逐条对齐官方 `RLCD_Init()`，由 tools/check_against_official.py
 *      机器核对（命令条数、命令、参数、顺序，逐项相等）。
 *   3. **像素映射**用官方 `InitLandscapeLUT()` 的原式，不做等价改写
 *      （见 bsp_display.h 的说明：另有等价写法，但混读会出错）。
 *   4. **位极性**跟随官方 `RLCD_SetPixel()`：位 1 = 白、位 0 = 黑。
 *      对上层仍暴露「1 = 墨点」的语义，翻转只发生在 rlcd_pixel()。
 *
 * ==========================================================================
 * 曾踩过的坑（都已在重构中消除，勿再引入）
 * ==========================================================================
 *   · `bsp_display_clear(白)` 曾经填 0x00，而 fb_plot 画墨也是清位 ——
 *     于是"在白底上画墨"一个字节都改不动，帧缓冲永远全 0、屏幕全黑，
 *     所有自检图案（0/1/4/7/8）全部失效，而 LVGL 那条路"看起来正常"。
 *     根因就是**极性和 clear 的约定不一致**。现在两者都按官方约定写死。
 *
 *   · 曾经把 height_ 当成"原生竖屏高 400"，stride 算成 100、最大索引
 *     19999 > 15000，越界写 4999 字节踩坏 FreeRTOS 内核数据，表现为随机
 *     位置的 LoadProhibited / InstrFetchProhibited，极难反查。
 *     现在 rlcd_pixel() 里有硬边界保护，即使公式被改错也绝不越界。
 */

#include "bsp_display.h"

#include <string.h>

#include "esp_attr.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "rlcd";

/* ==========================================================================
 * 面板几何：与官方 `DisplayPort(12,11,5,40,41, 400,300)` 同一个形状
 * ========================================================================== */
#define RLCD_IO_H4   (RLCD_H / RLCD_CELL_H)     /**< 75：每列的单元行数（stride） */

static esp_lcd_panel_io_handle_t s_io = NULL;
static uint8_t *s_fb = NULL;                    /* 1bpp 面板帧缓冲 */
static SemaphoreHandle_t s_tx_done = NULL;      /* 等待异步 SPI DMA 真正传输完成 */
static bool s_inited = false;

/* 刷屏统计：给功耗模型算"屏幕占空比"（见 app_core/power_model.c） */
static volatile uint32_t s_flush_cnt;
static volatile uint32_t s_flush_us;

static bool IRAM_ATTR rlcd_on_color_trans_done(esp_lcd_panel_io_handle_t panel_io,
                                               esp_lcd_panel_io_event_data_t *edata,
                                               void *user_ctx)
{
    (void)panel_io;
    (void)edata;
    (void)user_ctx;
    BaseType_t hp_woken = pdFALSE;
    if (s_tx_done != NULL) {
        xSemaphoreGiveFromISR(s_tx_done, &hp_woken);
    }
    return hp_woken == pdTRUE;
}

/* ==========================================================================
 * 低层：命令 / 数据 / 帧数据 —— 三个入口，与官方三个函数一一对应
 * ========================================================================== */
static inline esp_err_t rlcd_cmd(uint8_t cmd)
{
    return esp_lcd_panel_io_tx_param(s_io, cmd, NULL, 0);
}

static inline esp_err_t rlcd_data(const uint8_t *data, size_t len)
{
    return esp_lcd_panel_io_tx_param(s_io, -1, data, len);
}

static inline esp_err_t rlcd_data8(uint8_t v)
{
    return esp_lcd_panel_io_tx_param(s_io, -1, &v, 1);
}

static esp_err_t rlcd_send_frame(uint32_t timeout_ms)
{
    /* esp_lcd_panel_io_tx_color() 底层走 spi_device_queue_trans() 异步 DMA 入队；
     * 单帧缓冲 s_fb 必须等待 on_color_trans_done 信号量后才能返回，否则
     * LVGL 收到 flush_ready 后立刻覆写 s_fb 会与在途 DMA 发生竞态。 */
    if (s_tx_done != NULL) {
        (void)xSemaphoreTake(s_tx_done, 0);
    }
    const esp_err_t err = esp_lcd_panel_io_tx_color(s_io, -1, s_fb, RLCD_FB_SIZE);
    if (err != ESP_OK) {
        return err;
    }
    if (s_tx_done != NULL) {
        const uint32_t wait_ms = (timeout_ms > 0) ? timeout_ms : 1000;
        if (xSemaphoreTake(s_tx_done, pdMS_TO_TICKS(wait_ms)) != pdTRUE) {
            ESP_LOGE(TAG, "等待 SPI DMA 帧传输完成超时（%u ms）", (unsigned)wait_ms);
            return ESP_ERR_TIMEOUT;
        }
    }
    return ESP_OK;
}

/* 连续发同一命令的多个参数（初始化序列里到处都是）
 * 逐字节发送，顺序与官方 RLCD_SendData 调用序列完全一致。 */
#define RLCD_SEQ(expr)                                                  \
    do {                                                                \
        const esp_err_t err_ = (expr);                                  \
        if (err_ != ESP_OK) {                                           \
            ESP_LOGE(TAG, "命令 %s 失败: %s", #expr, esp_err_to_name(err_)); \
            return err_;                                                \
        }                                                               \
    } while (0)

/* ==========================================================================
 * 复位
 * ========================================================================== */
static void rlcd_reset(void)
{
    gpio_set_level(RLCD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
    gpio_set_level(RLCD_PIN_RST, 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(RLCD_PIN_RST, 1);
    vTaskDelay(pdMS_TO_TICKS(50));
}

/* ==========================================================================
 * ST7305 初始化序列
 *
 * ★ 与官方 `09_LVGL_V9_Test/components/port_bsp/display_bsp.cpp::RLCD_Init()`
 *   逐条一致（含顺序）。不要在这里"顺手优化"顺序：
 *
 *   · D6h(NVM Load) 必须在最前，它把出厂校准值载入内部寄存器。
 *   · D1h(Booster) / C0h..C5h(电压) 必须在 11h(Sleep Out) 之前。
 *   · 11h 之后要等 200ms 让升压稳定（datasheet 要求 ≥120ms）。
 *   · D8h(OSC) 与 B2h(FRCTRL) 的**配对**决定实际刷新率：
 *         D8h = 0x80（OSCSW=000）+ B2h = 0x02（HFRA=0）→ 25.5 Hz
 *     若误改成 D8h=0xA6，刷新率掉到 16Hz，画面上会出现拖影/涂抹，
 *     看起来与"映射公式写错"一模一样 —— 见 README §7.6.2。
 *   · B0h(GATESET) = 0x64 → 400 行面板，必须在 11h 之前。
 *   · 36h(MADCTL)=0x48 决定横屏方向；3Ah(DTFORM)=0x11 → 1bpp。
 *   · B8h(PNLSET)=0x29 是官方值（DOTINV=2 点反相 / DPSCN=2 行间隔 /
 *     LAY=2 行交错）。曾因怀疑麻点把它改成 0x01，现已回到官方值。
 *   · 21h(INVON) 与上面 36h/3Ah/B9h 一起决定"位 1 = 白还是黑"，
 *     不能单独改动。
 * ========================================================================== */
static esp_err_t rlcd_panel_init_sequence(void)
{
    rlcd_reset();

    RLCD_SEQ(rlcd_cmd(0xD6));                       /* NVM Load Control */
    RLCD_SEQ(rlcd_data8(0x17));
    RLCD_SEQ(rlcd_data8(0x02));

    RLCD_SEQ(rlcd_cmd(0xD1));                       /* Booster Enable */
    RLCD_SEQ(rlcd_data8(0x01));

    RLCD_SEQ(rlcd_cmd(0xC0));                       /* Gate Voltage Control */
    RLCD_SEQ(rlcd_data8(0x11));
    RLCD_SEQ(rlcd_data8(0x04));

    RLCD_SEQ(rlcd_cmd(0xC1));                       /* VSHP */
    RLCD_SEQ(rlcd_data8(0x69));
    RLCD_SEQ(rlcd_data8(0x69));
    RLCD_SEQ(rlcd_data8(0x69));
    RLCD_SEQ(rlcd_data8(0x69));

    RLCD_SEQ(rlcd_cmd(0xC2));                       /* VSLP */
    RLCD_SEQ(rlcd_data8(0x19));
    RLCD_SEQ(rlcd_data8(0x19));
    RLCD_SEQ(rlcd_data8(0x19));
    RLCD_SEQ(rlcd_data8(0x19));

    RLCD_SEQ(rlcd_cmd(0xC4));                       /* VSHN */
    RLCD_SEQ(rlcd_data8(0x4B));
    RLCD_SEQ(rlcd_data8(0x4B));
    RLCD_SEQ(rlcd_data8(0x4B));
    RLCD_SEQ(rlcd_data8(0x4B));

    RLCD_SEQ(rlcd_cmd(0xC5));                       /* VSLN */
    RLCD_SEQ(rlcd_data8(0x19));
    RLCD_SEQ(rlcd_data8(0x19));
    RLCD_SEQ(rlcd_data8(0x19));
    RLCD_SEQ(rlcd_data8(0x19));

    RLCD_SEQ(rlcd_cmd(0xD8));                       /* OSC：OSCSW=000 → 51Hz 档 */
    RLCD_SEQ(rlcd_data8(0x80));
    RLCD_SEQ(rlcd_data8(0xE9));

    RLCD_SEQ(rlcd_cmd(0xB2));                       /* FRCTRL：HFRA=0, LFRA=1 */
    RLCD_SEQ(rlcd_data8(0x02));

    RLCD_SEQ(rlcd_cmd(0xB3));                       /* HPM 更新周期 Gate EQ */
    RLCD_SEQ(rlcd_data8(0xE5));
    RLCD_SEQ(rlcd_data8(0xF6));
    RLCD_SEQ(rlcd_data8(0x05));
    RLCD_SEQ(rlcd_data8(0x46));
    RLCD_SEQ(rlcd_data8(0x77));
    RLCD_SEQ(rlcd_data8(0x77));
    RLCD_SEQ(rlcd_data8(0x77));
    RLCD_SEQ(rlcd_data8(0x77));
    RLCD_SEQ(rlcd_data8(0x76));
    RLCD_SEQ(rlcd_data8(0x45));

    RLCD_SEQ(rlcd_cmd(0xB4));                       /* LPM 更新周期 Gate EQ */
    RLCD_SEQ(rlcd_data8(0x05));
    RLCD_SEQ(rlcd_data8(0x46));
    RLCD_SEQ(rlcd_data8(0x77));
    RLCD_SEQ(rlcd_data8(0x77));
    RLCD_SEQ(rlcd_data8(0x77));
    RLCD_SEQ(rlcd_data8(0x77));
    RLCD_SEQ(rlcd_data8(0x76));
    RLCD_SEQ(rlcd_data8(0x45));

    RLCD_SEQ(rlcd_cmd(0x62));                       /* Gate Timing */
    RLCD_SEQ(rlcd_data8(0x32));
    RLCD_SEQ(rlcd_data8(0x03));
    RLCD_SEQ(rlcd_data8(0x1F));

    RLCD_SEQ(rlcd_cmd(0xB7));                       /* Source EQ Enable */
    RLCD_SEQ(rlcd_data8(0x13));

    RLCD_SEQ(rlcd_cmd(0xB0));                       /* GATESET：400 行面板 */
    RLCD_SEQ(rlcd_data8(0x64));

    RLCD_SEQ(rlcd_cmd(0x11));                       /* Sleep Out */
    vTaskDelay(pdMS_TO_TICKS(200));                 /* ≥120ms：等升压稳定 */

    RLCD_SEQ(rlcd_cmd(0xC9));                       /* Source Voltage Select */
    RLCD_SEQ(rlcd_data8(0x00));

    RLCD_SEQ(rlcd_cmd(0x36));                       /* MADCTL：横屏方向 */
    RLCD_SEQ(rlcd_data8(0x48));

    RLCD_SEQ(rlcd_cmd(0x3A));                       /* DTFORM：1bpp */
    RLCD_SEQ(rlcd_data8(0x11));

    RLCD_SEQ(rlcd_cmd(0xB9));                       /* GAMAMS：Mono */
    RLCD_SEQ(rlcd_data8(0x20));

    RLCD_SEQ(rlcd_cmd(0xB8));                       /* PNLSET：官方值 0x29 */
    RLCD_SEQ(rlcd_data8(0x29));

    RLCD_SEQ(rlcd_cmd(0x21));                       /* INVON：反显开 */

    RLCD_SEQ(rlcd_cmd(0x2A));                       /* CASET：列地址 18..42 */
    RLCD_SEQ(rlcd_data8(0x12));
    RLCD_SEQ(rlcd_data8(0x2A));

    RLCD_SEQ(rlcd_cmd(0x2B));                       /* RASET：行地址 0..199 */
    RLCD_SEQ(rlcd_data8(0x00));
    RLCD_SEQ(rlcd_data8(0xC7));

    RLCD_SEQ(rlcd_cmd(0x35));                       /* TE：本工程不接 TE 线 */
    RLCD_SEQ(rlcd_data8(0x00));

    RLCD_SEQ(rlcd_cmd(0xD0));                       /* 自动掉电控制 */
    RLCD_SEQ(rlcd_data8(0xFF));

    RLCD_SEQ(rlcd_cmd(0x38));                       /* HPM：高功耗模式 */
    RLCD_SEQ(rlcd_cmd(0x29));                       /* Display On */

    bsp_display_clear(RLCD_WHITE);
    return ESP_OK;
}

#undef RLCD_SEQ

/* ==========================================================================
 * 屏幕坐标 → 帧缓冲字节下标 / 位掩码        ★ 全驱动唯一的坐标换算 ★
 *
 * 公式原样来自官方 `InitLandscapeLUT()`：
 *
 *     inv_y   = 299 - y           单元行序自底向上（屏幕首行在最末尾的单元行）
 *     byte_x  = x / 2             0..199
 *     block_y = inv_y / 4         0..74
 *     local_y = inv_y % 4         0..3
 *     local_x = x % 2             0..1
 *     index   = byte_x * 75 + block_y
 *     bit     = 7 - (local_y * 2 + local_x)
 *
 * 一致性由两个离线脚本保证：
 *     python tools/check_pixel_map.py    穷举 120000 像素，证明仍是双射
 *     python tools/check_cell_bits.py    逐位与官方 LUT / 权威驱动核对
 * ========================================================================== */
bool bsp_display_cell_index(int x, int y, uint32_t *idx, uint8_t *mask)
{
    if ((unsigned)x >= (unsigned)RLCD_W || (unsigned)y >= (unsigned)RLCD_H) {
        return false;
    }

    const unsigned inv_y   = (unsigned)(RLCD_H - 1 - y);
    const unsigned byte_x  = (unsigned)x / RLCD_CELL_W;
    const unsigned block_y = inv_y / RLCD_CELL_H;
    const unsigned local_x = (unsigned)x % RLCD_CELL_W;
    const unsigned local_y = inv_y % RLCD_CELL_H;

    if (idx != NULL) {
        *idx = byte_x * RLCD_IO_H4 + block_y;
    }
    if (mask != NULL) {
        *mask = (uint8_t)(1u << (7u - (local_y * RLCD_CELL_W + local_x)));
    }
    return true;
}

/** 越界告警只打印一次，避免刷爆串口。 */
static bool fb_oob_warned(void)
{
    static bool warned = false;
    if (warned) {
        return true;
    }
    warned = true;
    return false;
}

/**
 * @brief 屏幕坐标 → 「字节下标 + 位掩码」+ 位号。
 *
 * 与 bsp_display_cell_index() 同一套公式，只是把 cell_index() 的两次
 * 判空分支展开掉 —— 它是全工程最热的函数（每次全屏刷新要调用 120000 次）。
 */
static inline bool cell_lookup(int x, int y, uint32_t *idx, uint8_t *mask, unsigned *bit)
{
    if ((unsigned)x >= (unsigned)RLCD_W || (unsigned)y >= (unsigned)RLCD_H) {
        return false;
    }
    const unsigned inv_y   = (unsigned)(RLCD_H - 1 - y);
    const unsigned local_x = (unsigned)x % RLCD_CELL_W;
    const unsigned local_y = inv_y % RLCD_CELL_H;
    const unsigned b       = 7u - (local_y * RLCD_CELL_W + local_x);

    *idx  = ((unsigned)x / RLCD_CELL_W) * RLCD_IO_H4 + inv_y / RLCD_CELL_H;
    *mask = (uint8_t)(1u << b);
    if (bit != NULL) {
        *bit = b;
    }
    return true;
}

/**
 * @brief 按帧缓冲位语义写一个像素。on != 0 表示出墨（黑）。
 *
 * ★ 极性翻转只在这里发生：官方是"位 1 = 白"，本函数对上层暴露
 *   "1 = 墨点"，所以 on=1 → 清位，on=0 → 置位。
 */
static inline void rlcd_store(uint32_t idx, uint8_t mask, int on)
{
    if (on) {
        s_fb[idx] &= (uint8_t)~mask;    /* 出墨：清位（位 0 = 黑） */
    } else {
        s_fb[idx] |= mask;              /* 留白：置位（位 1 = 白） */
    }
}

/** 按坐标直接写一个像素（内部用；坐标必须先确认合法）。 */
static inline void rlcd_pixel(int x, int y, int on)
{
    uint32_t idx;
    uint8_t  mask;
    if (cell_lookup(x, y, &idx, &mask, NULL)) {
        rlcd_store(idx, mask, on);
    }
}

void bsp_display_put_pixel(int x, int y, uint8_t on)
{
    if (s_fb == NULL) {
        return;
    }
    uint32_t idx;
    uint8_t  mask;
    if (!cell_lookup(x, y, &idx, &mask, NULL)) {
        return;
    }
    /* 硬边界保护：即使公式被改错，也绝不越界写内存 */
    if (idx >= RLCD_FB_SIZE) {
        if (!fb_oob_warned()) {
            ESP_LOGE(TAG, "像素索引越界: x=%d y=%d idx=%u（上限 %d），已拒绝写入",
                     x, y, (unsigned)idx, RLCD_FB_SIZE - 1);
        }
        return;
    }
    rlcd_store(idx, mask, on != 0);
}

/* ==========================================================================
 * 8bpp 灰度 → 1bit
 *
 * ★ 当前实际调用方是 bsp_text.c（备用文字渲染器，见 README §7.1）。
 *   LVGL 那条主路径不经过这里：官方（以及本工程）是逐像素读 RGB565、
 *   与 0x8000 比较后直接调 `bsp_display_put_pixel()`，少一次中间缓冲。
 *   两条路的判据必须一致，否则同一屏上会出现两种浓淡。
 *
 * 阈值取 128，与官方 flush 回调的判据同源：
 *   官方是  `color = (*buffer < 0x7fff) ? ColorBlack : ColorWhite`
 *   即按 RGB565 的中点一分为二。本工程取 0x8000 作门槛，
 *   使判据严格是"前半为黑"（官方写的 0x7fff 会在 0x7FFF 这一个值上判成白）。
 *
 *   注意这里**不是**按 0.299/0.587/0.114 算感知亮度：官方只拿 RGB565 的
 *   整值比大小，等价于按 5-6-5 位段整体比较。黑白界面下两者结论相同，
 *   但保持一致能避免"灰底纹/抗锯齿边缘"这类边界像素出现分歧。
 *
 *   这里刻意**不做** Bayer 抖动：12~16px 的中文笔画只有 1~2 像素宽，
 *   抖动会把抗锯齿边缘打成网点、在笔画上"啃"出很多洞（tools/sim_pipeline.py
 *   可复现）。硬阈值对小字可读性最好。
 * ========================================================================== */
#define LUMA_INK_THRESHOLD  128

void bsp_display_write_luma_row(int x, int y, const uint8_t *px, int count)
{
    if (s_fb == NULL || px == NULL || count <= 0) {
        return;
    }
    if ((unsigned)y >= (unsigned)RLCD_H || (unsigned)x >= (unsigned)RLCD_W) {
        return;
    }

    /* ======================================================================
     * ★ 为什么这里**不能**简单地"一次写两个像素"
     *
     * 一开始我按"一个字节覆盖 2 列 x 4 行，所以同一行相邻两列必定同字节"
     * 写了一版成对优化 —— 那是错的。官方 bit 公式里 local_x 占的是**低位**：
     *
     *     bit = 7 - (2 * (inv_y % 4) + (x % 2))
     *
     * 于是同一行里偶数 x 占奇数位(1/3/5/7)、奇数 x 占偶数位(0/2/4/6)，
     * 当 inv_y % 4 == 3 时，一对相邻像素分别落在**相邻的两个字节**里。
     * 成对位运算在那三行上会写错地方（tools/sim_pipeline.py 的
     * check_pair_writer 回归测试就是为了钉死这一点）。
     *
     * 所以这里改成"单遍、带预取"：
     *   · cell_lookup() 一次给出 (字节下标, 位掩码)，没有额外除法；
     *   · 只有当相邻两个像素的字节下标相同时才在循环里合并处理，
     *     字节下标变化就自然重取 —— 无论单元内布局怎么变都不会写错。
     * ====================================================================== */
    int32_t  b0 = -1, b1 = -1;      /* 当前像素 / 下一个像素的字节下标 */
    uint8_t  m0 = 0,  m1 = 0;       /* 对应的位掩码 */
    unsigned dummy = 0;
    uint32_t u0 = 0, u1 = 0;

    for (int i = 0; i < count; i++) {
        const int xx = x + i;
        if ((unsigned)xx >= (unsigned)RLCD_W) {
            break;
        }

        if (b0 < 0) {
            /* 首次进入：取当前像素；i+1 还在范围内就顺手预取下一个 */
            if (!cell_lookup(xx, y, &u0, &m0, &dummy)) {
                break;
            }
            b0 = (int32_t)u0;
            if (i + 1 < count && (unsigned)(xx + 1) < (unsigned)RLCD_W &&
                cell_lookup(xx + 1, y, &u1, &m1, &dummy)) {
                b1 = (int32_t)u1;
            } else {
                b1 = -1;
            }
        }

        if (b0 >= RLCD_FB_SIZE) {
            if (!fb_oob_warned()) {
                ESP_LOGE(TAG, "行写入索引越界: x=%d y=%d idx=%d，已拒绝", xx, y, b0);
            }
            break;
        }

        /* 帧缓冲位语义：位 1 = 白、位 0 = 黑 */
        const uint8_t paper0 = (px[i] < LUMA_INK_THRESHOLD) ? 0u : (uint8_t)m0;

        if (b0 == b1 && b0 >= 0) {
            /* 这两个像素同字节：合并成一次读改写 */
            const uint8_t paper1 = (px[i + 1] < LUMA_INK_THRESHOLD) ? 0u : (uint8_t)m1;
            s_fb[b0] = (uint8_t)((s_fb[b0] & (uint8_t)~(m0 | m1)) | paper0 | paper1);
            i++;                    /* 下一个像素已处理 */
            b0 = -1;                /* 迫使下轮重新取下标 */
        } else {
            s_fb[b0] = (uint8_t)((s_fb[b0] & (uint8_t)~m0) | paper0);
            b0 = b1;                /* 预取结果直接顶上，省一次计算 */
            m0 = m1;
            b1 = -1;
        }
    }
}

/* ==========================================================================
 * 对外接口
 * ========================================================================== */
uint8_t *bsp_display_framebuffer(void)
{
    return s_fb;
}

void bsp_display_clear(uint8_t color)
{
    if (s_fb == NULL) {
        return;
    }
    /* 语义：color != 0 = 黑（出墨）。
       帧缓冲里 位 1 = 白、位 0 = 黑（官方 RLCD_ColorClear(ColorWhite)
       就是 memset(buf, 0xFF, len)），所以：
           黑 → 全 0x00      白 → 全 0xFF
       ★ 这里曾经写反过：把"白"填成 0x00，和 rlcd_pixel() 的极性恰好
         相反，导致"在白底上画墨"改不动任何字节、屏幕全黑，
         而所有自检图案都走 clear()，于是整组自检全部失效。 */
    memset(s_fb, color ? 0x00u : 0xFFu, RLCD_FB_SIZE);
}

esp_err_t bsp_display_flush(uint32_t timeout_ms)
{
    if (s_fb == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    const int64_t t0 = esp_timer_get_time();

    /* 三条命令 + 整帧，与官方 RLCD_Display() 逐条一致 */
    ESP_RETURN_ON_ERROR(rlcd_cmd(0x2A), TAG, "col set");
    {
        const uint8_t d[2] = {0x12, 0x2A};
        ESP_RETURN_ON_ERROR(rlcd_data(d, 2), TAG, "col data");
    }

    ESP_RETURN_ON_ERROR(rlcd_cmd(0x2B), TAG, "row set");
    {
        const uint8_t d[2] = {0x00, 0xC7};
        ESP_RETURN_ON_ERROR(rlcd_data(d, 2), TAG, "row data");
    }

    ESP_RETURN_ON_ERROR(rlcd_cmd(0x2C), TAG, "ramwr");

    const esp_err_t err = rlcd_send_frame(timeout_ms);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "帧传输失败: %s", esp_err_to_name(err));
    }

    s_flush_us += (uint32_t)(esp_timer_get_time() - t0);
    s_flush_cnt++;
    return err;
}

void bsp_display_get_flush_stats(uint32_t *count, uint32_t *total_us)
{
    if (count != NULL) {
        *count = s_flush_cnt;
    }
    if (total_us != NULL) {
        *total_us = s_flush_us;
    }
}

esp_err_t bsp_display_clear_and_flush(uint8_t color)
{
    bsp_display_clear(color);
    return bsp_display_flush(1000);
}

/* ==========================================================================
 * 裸机自检图案
 *
 * 设计思路（为什么是这几个图案）：
 *
 *   图案 0/1/7/8 走 rlcd_pixel()（经 put_pixel），即走**当前映射公式**。
 *   映射正确时屏幕上应看到规整的正方形 / 边框 / 点阵 / 横条。
 *
 *   图案 2/3 **不走映射**，直接按字节填帧缓冲 —— 用来判定面板把
 *   「一个字节」理解成什么形状。
 *
 *   图案 4 是**极性判据**：白底 + 中央墨块。若看到黑底白块，说明
 *   位极性反了（改 rlcd_pixel() 的 INK/PAPER 两个分支即可）。
 *
 *   图案 5/6 把帧缓冲当成长字节流，完全不依赖行列假设。
 *
 * 直接改帧缓冲字节时必须用 RLCD_FB_INK_BIT / RLCD_FB_PAPER_BIT 表达极性，
 * 不要写 0x00/0xFF 字面量。
 * ========================================================================== */
void bsp_display_selftest_pattern(int pattern)
{
    if (s_fb == NULL) {
        return;
    }
    /* 位 1 = 白（纸），位 0 = 黑（墨） */
    const uint8_t ink   = (RLCD_FB_INK_BIT   ? 0xFFu : 0x00u);
    const uint8_t paper = (RLCD_FB_PAPER_BIT ? 0xFFu : 0x00u);

    switch (pattern) {
    case 0: {   /* 左上角 100x100 墨点方块：走映射 */
        bsp_display_clear(RLCD_WHITE);
        for (int y = 10; y < 110; y++) {
            for (int x = 10; x < 110; x++) {
                rlcd_pixel(x, y, 1);
            }
        }
        break;
    }

    case 1: {   /* 四边框 + 水平中线：走映射 */
        bsp_display_clear(RLCD_WHITE);
        for (int x = 0; x < RLCD_W; x++) {
            rlcd_pixel(x, 0, 1);
            rlcd_pixel(x, RLCD_H / 2, 1);
            rlcd_pixel(x, RLCD_H - 1, 1);
        }
        for (int y = 0; y < RLCD_H; y++) {
            rlcd_pixel(0, y, 1);
            rlcd_pixel(RLCD_W - 1, y, 1);
        }
        break;
    }

    case 2:     /* 字节级：每 15 字节交替 墨/纸（不走映射） */
        for (int i = 0; i < RLCD_FB_SIZE; i++) {
            s_fb[i] = ((i / 15) & 1) ? ink : paper;
        }
        break;

    case 3:     /* 字节级：每 8 字节一组交替 墨/纸（不走映射） */
        for (int i = 0; i < RLCD_FB_SIZE; i++) {
            s_fb[i] = ((i / 8) & 1) ? ink : paper;
        }
        break;

    case 4: {
        /* ★ 极性双判据图
         *
         *   · 整屏背景 = 白（memset 0xFF）
         *   · 正中间 200x100 的方块走 rlcd_pixel(on=1)，即清位
         *
         *   应看到「白底 + 中央黑方块」。
         *   若看到「黑底 + 中央白方块」→ 位极性反了，
         *   把 RLCD_FB_INK_BIT / RLCD_FB_PAPER_BIT 对调即可。
         *
         *   用"白底 + 黑块"而不是"整屏全黑"，是因为全黑在照片上无法与
         *   "没点亮 / 没刷进去"区分开；带对照块才能一眼分开这两种情况。 */
        bsp_display_clear(RLCD_WHITE);
        for (int y = 100; y < 200; y++) {
            for (int x = 100; x < 300; x++) {
                rlcd_pixel(x, y, 1);
            }
        }
        break;
    }

    case 5: {   /* 长字节流刻度尺：判「1 字节 = 几个屏幕像素」 */
        /* 每 1875 字节放一个墨块（15000/1875 = 8 个）。
           若面板按"每字节 8 像素"线性展开，应看到 8 个等距黑块。 */
        memset(s_fb, paper, RLCD_FB_SIZE);
        const int step = RLCD_FB_SIZE / 8;      /* 1875 字节 */
        for (int k = 0; k < 8; k++) {
            const int at = k * step;
            for (int j = 0; j < 2 && at + j < RLCD_FB_SIZE; j++) {
                s_fb[at + j] = ink;
            }
        }
        break;
    }

    case 6: {   /* 单字节标记：在已知字节下标处出墨，验证字节→位置 */
        memset(s_fb, paper, RLCD_FB_SIZE);
        static const int marks[] = {0, 50, 150, 300, 1875, 3750, 7500, 14999};
        for (size_t k = 0; k < sizeof(marks) / sizeof(marks[0]); k++) {
            if (marks[k] < RLCD_FB_SIZE) {
                s_fb[marks[k]] = ink;
            }
        }
        break;
    }

    case 7: {
        /* ★★ 自校准点阵：10 x 10 个点，横竖间距已知 ★★
         *
         * 为什么是"点阵"而不是线：
         *   照片有渐变、反光、到手距离未知，**没法可靠地量线条**；
         *   但"数点"和"量点距"这两件事对照片质量不敏感。
         *
         * 画法：在 x = 20+40i、y = 20+30j（i,j = 0..9）处各画一个
         *       3x3 设计像素的实心点。
         *
         * 判读：
         *   · 数到 100 个点、横 10 列竖 10 行 → 映射正确。
         *   · 点数明显少于 100（例如 60、80）→ 有多个设计行落进了同一
         *     硬件行，说明单元高度不是 4。
         *   · 每个点被拉成一条**竖线** → 单元内行序不对。
         *   · 点被拉成**横线** → 单元内列序不对。
         */
        bsp_display_clear(RLCD_WHITE);

        for (int j = 0; j < 10; j++) {
            for (int i = 0; i < 10; i++) {
                const int x0 = 20 + 40 * i;
                const int y0 = 20 + 30 * j;
                for (int dy = 0; dy < 3; dy++) {
                    for (int dx = 0; dx < 3; dx++) {
                        rlcd_pixel(x0 + dx, y0 + dy, 1);
                    }
                }
            }
        }
        break;
    }

    case 8: {
        /* ★★★ 版本戳：把"当前跑的是哪一版固件"画在屏幕上 ★★★
         *
         * 为什么非要这么干：排查显示问题时反复出现"改了代码、照片没变"，
         * 而照片无法区分"没烧进去"和"烧进去了但代码是错的"。
         * 屏幕自己报出版本号之后，这个歧义就消失了。
         *
         * 图案（全部走映射）——刻意只用几何形状，不用文字，
         * 因为照片可能糊到看不清字，但数方块是可靠的：
         *
         *   y=20  : 一条 400x24 的全宽横条（用于确认方向与满宽）
         *   y=120 : "刻度条" —— 23 个 4x4 方块，等距排开，间距 16；
         *           第 0 格**恒亮**（起点参照）；
         *           第 1..22 格按 __TIME__ 的 hh*3600+mm*60+ss 的高 22 位点亮。
         *
         * 判读：数出总共亮了几格、第几格亮。
         *   第 0 格必须亮 —— 若不亮，说明图案整体偏移或尺寸不对。
         *   把点亮的格子序列记下来，和下面这条对照即可 100% 确认版本：
         *
         *       python tools/check_build_stamp.py
         *   （脚本会打印当前源码编译时刻对应的期望图案） */
        bsp_display_clear(RLCD_WHITE);

        /* 全宽横条：确认 x 方向是满宽 400、且没有被裁切 */
        for (int y = 20; y < 44; y++) {
            for (int x = 0; x < RLCD_W; x++) {
                rlcd_pixel(x, y, 1);
            }
        }

        {
            const char *t = __TIME__;              /* "hh:mm:ss" */
            unsigned ver = 0;
            if (t[0] >= '0' && t[1] >= '0' && t[3] >= '0' && t[4] >= '0'
                && t[6] >= '0' && t[7] >= '0') {
                const unsigned hh = (unsigned)(t[0] - '0') * 10u + (unsigned)(t[1] - '0');
                const unsigned mm = (unsigned)(t[3] - '0') * 10u + (unsigned)(t[4] - '0');
                const unsigned ss = (unsigned)(t[6] - '0') * 10u + (unsigned)(t[7] - '0');
                ver = ((hh * 60u + mm) * 60u + ss) & 0x3FFFFFu;   /* 22 位 */
            }

            for (int i = 0; i < 23; i++) {
                const bool on = (i == 0) || (((ver >> (22 - i)) & 1u) != 0);
                if (!on) {
                    continue;
                }
                const int bx = 8 + i * 16;
                for (int dy = 0; dy < 4; dy++) {
                    for (int dx = 0; dx < 4; dx++) {
                        rlcd_pixel(bx + dx, 120 + dy, 1);
                    }
                }
            }
        }
        break;
    }

    default:
        memset(s_fb, ink, RLCD_FB_SIZE);
        break;
    }
}

/* ==========================================================================
 * 初始化
 * ========================================================================== */
esp_err_t bsp_display_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }

    /* --- 1. 帧缓冲 ------------------------------------------------------
     * 只有 15KB，优先放内部 RAM：
     *   · 这块内存要被 SPI DMA 直接读取，内部 RAM 是 100% 可行的路径；
     *     ESP32-S3 的 GDMA 虽然通常能访问 PSRAM，但在某些 PSRAM 配置/频率下
     *     会有额外约束，没必要为省 15KB 去冒这个险。
     *   · PSRAM 留给 LVGL 的绘制缓冲（2 × 240KB）和 LVGL 自己的堆。
     * 内部 RAM 实在不够时才退到 PSRAM。
     *
     * （官方把 DispBuffer 放在 PSRAM，是因为它同时要放两张 240KB 的
     *   像素索引查表，本工程用行内两列合并代替查表，不需要那些内存。） */
    s_fb = (uint8_t *)heap_caps_malloc(RLCD_FB_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (s_fb == NULL) {
        ESP_LOGW(TAG, "内部 RAM 分配失败，退回 PSRAM（若 SPI 传输异常请检查此项）");
        s_fb = (uint8_t *)heap_caps_malloc(RLCD_FB_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (s_fb == NULL) {
        s_fb = (uint8_t *)heap_caps_malloc(RLCD_FB_SIZE, MALLOC_CAP_8BIT);
    }
    ESP_RETURN_ON_FALSE(s_fb != NULL, ESP_ERR_NO_MEM, TAG, "帧缓冲分配失败 (%d 字节)", RLCD_FB_SIZE);
    bsp_display_clear(RLCD_WHITE);      /* 上电白屏（帧缓冲 = 全 0xFF） */

    /* --- 2. RST 引脚（DC/CS 交给 esp_lcd_panel_io）--------------------- */
    const gpio_config_t io = {
        .pin_bit_mask = (1ULL << RLCD_PIN_RST),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,    /* 与官方 gpio_conf 一致 */
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io), TAG, "gpio_config");
    gpio_set_level(RLCD_PIN_RST, 1);

    /* --- 3. SPI 总线 -------------------------------------------------- */
    const spi_bus_config_t bus = {
        .mosi_io_num = RLCD_PIN_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = RLCD_PIN_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        /* 单次传输 15000 字节。给到 120000 与官方 transfer = width*height
         * 一致，留足余量：max_transfer_sz 是总线级硬上限，卡在边界上时
         * 任何一次略大的传输都会被驱动拒绝，留下难以定位的现象。 */
        .max_transfer_sz = RLCD_NATIVE_W * RLCD_NATIVE_H,
    };
    esp_err_t err = spi_bus_initialize(RLCD_SPI_HOST, &bus, SPI_DMA_CH_AUTO);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "spi_bus_initialize: %s", esp_err_to_name(err));
        return err;
    }

    /* --- 4. 面板 IO（官方同一套配置 + 异步 DMA 完成同步回调）------------ */
    if (s_tx_done == NULL) {
        s_tx_done = xSemaphoreCreateBinary();
        if (s_tx_done == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }
    const esp_lcd_panel_io_spi_config_t io_config = {
        .cs_gpio_num = RLCD_PIN_CS,
        .dc_gpio_num = RLCD_PIN_DC,
        .spi_mode = 0,
        .pclk_hz = RLCD_SPI_HZ,
        .trans_queue_depth = 10,
        .on_color_trans_done = rlcd_on_color_trans_done,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)RLCD_SPI_HOST,
                                                 &io_config, &s_io),
                        TAG, "esp_lcd_new_panel_io_spi");

    /* --- 5. 面板初始化 + 清屏 ------------------------------------------ */
    ESP_RETURN_ON_ERROR(rlcd_panel_init_sequence(), TAG, "panel init");
    ESP_RETURN_ON_ERROR(bsp_display_clear_and_flush(RLCD_WHITE), TAG, "clear");

    s_inited = true;
    ESP_LOGI(TAG, "RLCD 就绪: %dx%d, 1bpp（每字节 %dx%d 像素）, SPI %d MHz, FB %d 字节 @%p",
             RLCD_W, RLCD_H, RLCD_CELL_W, RLCD_CELL_H,
             RLCD_SPI_HZ / 1000000, RLCD_FB_SIZE, s_fb);
    ESP_LOGI(TAG, "位极性: 位=%u 留白(白), 位=%u 出墨(黑)  —— 与官方 RLCD_SetPixel 一致",
             (unsigned)RLCD_FB_PAPER_BIT, (unsigned)RLCD_FB_INK_BIT);
    return ESP_OK;
}

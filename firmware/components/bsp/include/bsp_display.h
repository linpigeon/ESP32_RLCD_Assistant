/**
 * @file bsp_display.h
 * @brief 4.2" 全反射屏（RLCD / ST7305）低层驱动 —— 与微雪官方 Demo 逐项对齐。
 *
 * ==========================================================================
 * 权威参考
 * ==========================================================================
 * 本文件与 bsp_display.c 的映射、极性、初始化序列，全部照抄同一块面板上
 * "确认能正常显示"的官方实现：
 *
 *     02_ESP-IDF/09_LVGL_V9_Test/
 *       ├─ components/port_bsp/display_bsp.cpp   InitLandscapeLUT() + RLCD_Init()
 *       ├─ main/main.cpp                         flush 回调 + 极性判断
 *       └─ components/app_bsp/lvgl_bsp.cpp       RGB565 + FULL 渲染
 *
 * 选 09_LVGL_V9_Test 而不是 10_FactoryProgram 作为基准，原因有二：
 *   1. 它是微雪唯一用 **LVGL v9** 的示例，与本工程的 LVGL v9.3 同大版本；
 *   2. 它是唯一做了 16bpp → 1bpp **阈值量化**的示例，正是本工程要做的事。
 * 两份示例的显示驱动内核（初始化序列 / 位序公式 / 极性）完全一致，
 * 只有 09 的 0xC4h 从 0x41 改成 0x4B、并去掉了一个多余的 D6h 延时。
 * 用 `python tools/check_against_official.py` 可机器核对，改驱动后必跑。
 *
 * ==========================================================================
 * 硬件事实
 * ==========================================================================
 *   · 面板原生 300 x 400（竖屏）；本工程横屏使用，逻辑坐标 400 x 300
 *   · 颜色 1 bit/像素（DTFORM 3Ah = 0x11，B9h GAMA=1 → Mono）
 *   · 帧缓冲 15000 字节 = 400*300/8，即**每字节 8 个像素**
 *   · 接口 SPI（只写）；无背光、无触摸、不接 TE
 *
 * ==========================================================================
 * ★★ 一个字节 = 2 列 x 4 行（显示单元 cell）★★
 * ==========================================================================
 * 这是 ST7305 mono 模式下唯一需要真正理解的东西，也是全工程最容易搞错的
 * 一处。官方 `InitLandscapeLUT()` 的公式（本工程逐字采用）：
 *
 *     inv_y    = 299 - y
 *     byte_x   = x / 2            // 0..199    单元列
 *     block_y  = inv_y / 4        // 0..74     单元行
 *     local_x  = x % 2            // 单元内列
 *     local_y  = inv_y % 4        // 单元内行（自底向上）
 *     index    = byte_x * 75 + block_y          0..14999
 *     bit      = 7 - (local_y * 2 + local_x)    7..0
 *
 * 单元内位序（x=0..1 为该单元的两列）：
 *
 *     bit7 bit6 | bit5 bit4 | bit3 bit2 | bit1 bit0
 *      顶右 顶左 |  2右  2左  |  3右  3左  |  底右 底左
 *
 * 两句话记住它：
 *   1. **bit 越大越靠上**（bit7/6 是单元最上面一行）；
 *   2. **同一行内，左列占偶数位**。
 *
 * ⚠ 另有一种写法（rtt-pkgs-st7305 的 `write_pix_raw`）：
 *
 *     index = (inv_y / 4) * 200 + (x / 2)          // 列优先：先排满一列单元
 *     bit   = 6 + (x % 2) - 2 * (y % 4)            // 列号占**奇数**位
 *
 *   它与官方公式**逐像素等价**，但等价关系不是"同一个公式的改写"，
 *   而是**下标转置 + 字节内位序镜像**：
 *
 *     T(i) = (i % 75) * 200 + (i / 75)             // 200x75 下标网格的转置
 *     rtt_index == T(官方 index)
 *     rtt_bit   == 7 - 官方 bit + (left ? +1 : -1)
 *
 *   再叠加两边**相反**的位极性（rtt: 置位 = 黑；官方: 置位 = 白），
 *   同一物理像素最终写出的硬件状态完全相同。两条路殊途同归 ——
 *   但混读代码时极易误判成"公式不一致"，或者"随手替换一下没关系"。
 *   本工程**只用官方这一种写法**；等价性由 tools/check_cell_bits.py
 *   逐位验证，`tools/check_against_official.py` 则穷举 120000 个像素
 *   比对本驱动与官方 LUT 的输出。
 *
 *   注意：**不是**「一个字节 = 8 个水平相邻像素」的朴素 1bpp 位图。
 *   用错位序的典型现象是文字被撕成横条纹（"涂抹"），而版式位置仍正确。
 *
 * ==========================================================================
 * ★ 位极性：1 = 出墨（黑），0 = 留白（白）
 * ==========================================================================
 * 官方 `RLCD_SetPixel()` 的语义只有两行：
 *
 *     if (color) *p |= mask;      // color = 0xFF (ColorWhite) → 置位
 *     else       *p &= ~mask;     // color = 0x00 (ColorBlack) → 清位
 *
 * 也就是说帧缓冲里的位直接就是颜色：**位 1 = 白，位 0 = 黑**。
 * 官方 `RLCD_ColorClear(ColorWhite)` 就是 `memset(buf, 0xFF, 15000)`。
 *
 * 本工程对上层沿用「1 = 墨点」这一更直观的语义（`RLCD_BLACK` / `RLCD_WHITE`），
 * 翻转集中在 `rlcd_pixel()` / `bsp_display_write_luma_row()` 两处，并用
 * `RLCD_FB_INK_BIT` / `RLCD_FB_PAPER_BIT` 表达，不要在别处写 0/1 字面量。
 *
 * 关键约束：ST7305 是「整屏寻址」器件，本工程不做局部刷新窗口，
 * 每次刷新都把整个 15000 字节推给屏幕（@10MHz 约 12ms）。上层因此
 * 必须避免高频刷新 —— 见 ui/ui.c 的脏区检查。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ==========================================================================
 * 硬件引脚（ESP32-S3-RLCD-4.2 固定接线，勿随意更改）
 * ========================================================================== */
#define RLCD_PIN_MOSI  GPIO_NUM_12
#define RLCD_PIN_SCK   GPIO_NUM_11
#define RLCD_PIN_DC    GPIO_NUM_5
#define RLCD_PIN_CS    GPIO_NUM_40
#define RLCD_PIN_RST   GPIO_NUM_41
#define RLCD_PIN_TE    GPIO_NUM_6   /* 面板撕裂信号，本工程不启用（整屏刷新无需同步） */

#define RLCD_SPI_HOST  SPI3_HOST
#define RLCD_SPI_HZ    (10 * 1000 * 1000)   /* 与官方 pclk_hz 一致 */

/* 面板原生（竖屏）几何 */
#define RLCD_NATIVE_W  300
#define RLCD_NATIVE_H  400

/* 本工程使用方向（横屏，与官方 `DisplayPort(...,400,300)` 一致） */
#define RLCD_W         400
#define RLCD_H         300

/* 1bpp 帧缓冲大小：15000 字节 */
#define RLCD_FB_SIZE   ((RLCD_W * RLCD_H) / 8)

/* ==========================================================================
 * 显示单元（cell）几何
 *
 *   一个字节覆盖 RLCD_CELL_W 列 x RLCD_CELL_H 行像素。
 *   本板单色模式下是 2 x 4；单元列 200、单元行 75，合计 15000 字节。
 * ========================================================================== */
#define RLCD_CELL_W   2         /**< 一个字节覆盖的像素列数 */
#define RLCD_CELL_H   4         /**< 一个字节覆盖的像素行数（Mono 模式） */
#define RLCD_CELLS_X  (RLCD_W / RLCD_CELL_W)   /**< 200 */
#define RLCD_CELLS_Y  (RLCD_H / RLCD_CELL_H)   /**< 75  */

/* 兼容旧名（文档与工具脚本里用过 PIXS_PER_*） */
#define RLCD_PIXS_PER_ROW     RLCD_CELL_W
#define RLCD_PIXS_PER_COLUMN  RLCD_CELL_H

/* ==========================================================================
 * 帧缓冲位语义
 *
 *   位 = 1 留白（白，反射底色）；位 = 0 出墨（黑）。
 *   这是**面板的真实编码**（官方 color=0xFF 置位），不是可以随便改的偏好：
 *   改这里必须同时改 bsp_display_write_luma_row() 的判据。
 * ========================================================================== */
#define RLCD_FB_INK_BIT    0u   /**< 该位写出「墨点」（黑） */
#define RLCD_FB_PAPER_BIT  1u   /**< 该位留白（反射底色） */

/* 逻辑颜色（对上层的语义：1 = 墨点 / 黑） */
#define RLCD_BLACK     1u
#define RLCD_WHITE     0u

/* ==========================================================================
 * 生命周期
 * ========================================================================== */

/**
 * @brief 初始化 SPI 总线、复位面板、写入 ST7305 初始化序列并清屏。
 *
 * 必须在任何 RLCD_* 调用之前执行。内部走 esp_lcd_panel_io_spi，
 * 与官方 `DisplayPort` 构造函数完全一致（含 DC/CS 的处理）。
 */
esp_err_t bsp_display_init(void);

/**
 * @brief 用单色填满整个帧缓冲（不发送到面板）。
 *
 * @param color RLCD_BLACK(1) 或 RLCD_WHITE(0)；非 0 一律按黑处理。
 */
void bsp_display_clear(uint8_t color);

/**
 * @brief 把整个帧缓冲推送到面板。阻塞直到 DMA 传输完成。
 *
 * 内部先设 2Ah/2Bh 地址窗口，再发 2Ch + 15000 字节，与官方
 * `RLCD_Display()` 的三条命令逐条一致。
 *
 * @param timeout_ms 保留参数（esp_lcd 内部自管超时），当前未使用
 */
esp_err_t bsp_display_flush(uint32_t timeout_ms);

/**
 * @brief 取刷屏统计（累计次数 / 累计耗时），给功耗模型算占空比。
 *
 * 计数在 bsp_display_flush() 里累加，单调递增，永不回绕清零（32 位够 4 亿次）。
 */
void bsp_display_get_flush_stats(uint32_t *count, uint32_t *total_us);

/**
 * @brief clear + flush 的组合，用于开机清屏。
 */
esp_err_t bsp_display_clear_and_flush(uint8_t color);

/* ==========================================================================
 * 像素访问（横屏坐标系：x∈[0,400) y∈[0,300)）
 *
 *   语义统一为「1 = 墨点（黑）」。帧缓冲里的位极性由驱动内部翻转，
 *   调用方不需要、也不应该关心 RLCD_FB_INK_BIT。
 * ========================================================================== */

/** @brief 写单个像素，颜色取 0（白）或 1（黑/墨点）。越界自动忽略。 */
void bsp_display_put_pixel(int x, int y, uint8_t on);

/**
 * @brief 写整行像素，px 每字节 1 个像素（8bpp 亮度）。
 *
 * 这是给 LVGL 端口用的快速路径：LVGL 传进来的就是 8bpp 亮度，
 * 我们按阈值判黑/白，再展开到 2x4 单元里。
 *
 * 内部一次处理**两个相邻列**（它们必定落在同一个字节里），
 * 因此每像素只需一次索引计算 —— 与官方查表法同样快，但不吃
 * 240KB 的 PSRAM。
 *
 * @param x     起始 x
 * @param y     行号
 * @param px    8bpp 亮度数组（0=黑 ... 255=白）
 * @param count 像素个数
 */
void bsp_display_write_luma_row(int x, int y, const uint8_t *px, int count);

/**
 * @brief 取帧缓冲地址，供上层做批量位操作。
 *
 * ⚠ 该缓冲是**面板字节序**，不是朴素线性位图。要按面板语义改字节时，
 *   用 bsp_display_cell_index() 取字节下标与位掩码，并用
 *   RLCD_FB_INK_BIT / RLCD_FB_PAPER_BIT 表达极性。
 */
uint8_t *bsp_display_framebuffer(void);

/**
 * @brief 屏幕坐标 → 帧缓冲字节下标（0..14999）与位掩码。
 *
 * 这是全驱动唯一的坐标换算实现，供自检图案等需要直接操作帧缓冲的
 * 代码复用（不要再自己推导一份）。越界坐标返回 false。
 *
 * 公式即官方 `InitLandscapeLUT()`：
 *     idx  = (x / 2) * 75 + (299 - y) / 4
 *     mask = 1 << (7 - (2 * ((299 - y) % 4) + (x % 2)))
 */
bool bsp_display_cell_index(int x, int y, uint32_t *idx, uint8_t *mask);

/** 兼容旧名。 */
#define bsp_display_block_index(x, y, idx, mask) \
        bsp_display_cell_index((x), (y), (idx), (mask))

/**
 * @brief 裸机硬件自检：绕开 LVGL，直接向帧缓冲写已知图案并刷屏。
 *
 * 为什么需要：当屏幕出现条纹/重影时，若「电脑仿真清晰、上屏却花」，
 * 说明问题不在像素公式，而在更底层（SPI、帧缓冲、面板解读方式）。
 * 本函数用**语义绝对明确**的图案排除一切歧义：
 *
 *   pattern 0 : 左上角 100x100 墨点实心方块（走映射，应呈正方形）
 *   pattern 1 : 四边框 + 一条水平中线（走映射，判方向/镜像/行列换算）
 *   pattern 2 : 每 15 字节交替 0x00/0xFF（不走映射）→ 判字节分组方向
 *   pattern 3 : 每 8 字节一组交替 0x00/0xFF（不走映射）→ 与 2 对照
 *   pattern 4 : 白底 + 中央 200x100 墨块（判极性；黑底白块则极性反了）
 *   pattern 5 : 字节流刻度尺，每 1875 字节一个墨块 → 1 字节 = 几像素
 *   pattern 6 : 在已知字节下标处各点 1 个字节 → 定位字节流起点
 *   pattern 7 : 10x10 自校准点阵（数点 + 量点距，判映射与位序）
 *   pattern 8 : 版本戳：全宽横条 + 23 格版本条（确认烧的是哪一版）
 *
 * 其中 7 与 8 最有用：
 *   · 7 —— 点阵可以直接从照片上数出来，不依赖对屏幕边界的估计。
 *          应看到 100 个点、横 10 列竖 10 行、点距比 ≈ 4:3。
 *   · 8 —— 把 `__TIME__` 画成方块条，用 tools/check_build_stamp.py
 *          反查出"屏幕上报的是哪一版固件"，消除"改了没生效"的歧义。
 *
 * 串口会打印当前显示的是哪一张，因此判读结果无需猜测。
 *
 * @param pattern 图案编号 0..8
 */
void bsp_display_selftest_pattern(int pattern);

#ifdef __cplusplus
}
#endif

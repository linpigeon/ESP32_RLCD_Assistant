/**
 * @file lv_conf.h
 * @brief LVGL v9 配置文件 — 4.2" 单色反射屏(RLCD, ST7305, 400x300, 1bpp) 定制
 *
 * 设计要点：
 *   1. 显示缓冲用 **RGB565**（由 bsp_lvgl.c 的 lv_display_set_color_format
 *      指定），与官方 09_LVGL_V9_Test 一致。
 *      屏幕本身只有黑白两个状态，但不直接让 LVGL 画 1bpp：
 *      让 LVGL 以 16bpp 正常做抗锯齿、圆角、字形混合，再由 flush 回调
 *      按**硬阈值**降到 1bit（见 bsp_display.c 的 LUMA_INK_THRESHOLD）。
 *      ★ 不要改成有序抖动：12~16px 中文笔画只有 1~2 像素宽，
 *        抖动会在笔画上"啃"出洞，可读性反而变差（README §7.2）。
 *   2. 关闭所有与动画/渐变/阴影相关的特性
 *      反射屏刷新一次约 15~40ms，动画没有意义，而且阴影在 1bit 上很脏。
 *   3. 只编译自己生成的字体
 *      fonts/ 下的点阵字体由 tools/build_fonts.py 生成，字符集按界面文案裁剪，
 *      比整套 Montserrat/思源黑体省几十到几百 KB Flash。
 */

#ifndef LV_CONF_H
#define LV_CONF_H

/*====================
   颜色与显示
 *====================*/
/* LV_COLOR_DEPTH 只决定 lv_color_t 的大小与默认值；
   显示缓冲的实际格式由 lv_display_set_color_format() 决定（本工程 = RGB565）。*/
#define LV_COLOR_DEPTH 8

/* RLCD 无背光，没有「深色模式」概念；所有样式都在 ui_theme.c 里手工定义，
   因此关掉 LVGL 自带主题，省 Flash 也避免默认主题引入不需要的字体依赖 */
#define LV_USE_THEME_DEFAULT    0
#define LV_USE_THEME_SIMPLE     0
#define LV_USE_THEME_MONO       0

/*====================
   内存
 *====================*/
/* ★ 内存后端改成自定义（实现在 components/bsp/bsp_lvgl_mem.c）：
 *   LVGL 的对象/样式/文本全部优先从 PSRAM 分配，PSRAM 不足才回退内部 RAM。
 *   用 CLIB 时走 malloc()，而 CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL=4096 会让
 *   每个几百字节的对象都落在内部 RAM 里（150+ 个对象 ≈ 三四十 KB），
 *   那部分正是 TLS/OTA 最需要的。 */
#define LV_USE_STDLIB_MALLOC    LV_STDLIB_CUSTOM
#define LV_USE_STDLIB_STRING    LV_STDLIB_CLIB
#define LV_USE_STDLIB_SPRINTF   LV_STDLIB_CLIB

/* LVGL 自己的堆（不是绘制缓冲！绘制缓冲由 bsp_lvgl.c 直接从 PSRAM 分配）。
   注意构成：LVGL 的**内部对象与图层**都从这里出，
   2 x 234KB 的 RGB565 绘制缓冲不占这笔额度。 */
#define LV_MEM_SIZE             (128U * 1024U)

/*====================
   HAL / 系统
 *====================*/
#define LV_DEF_REFR_PERIOD      33      /* 与 BSP_LVGL_TASK_MAX_DELAY 对齐 */
#define LV_DPI_DEF              130     /* 4.2" 400x300，实际约 120dpi */

/*====================
   绘制后端
 *====================*/
#define LV_USE_DRAW_SW          1
#define LV_DRAW_SW_SUPPORT_RGB565       1
#define LV_DRAW_SW_SUPPORT_RGB565A8     1
#define LV_DRAW_SW_SUPPORT_RGB888       1
#define LV_DRAW_SW_SUPPORT_XRGB8888     1
#define LV_DRAW_SW_SUPPORT_ARGB8888     1
#define LV_DRAW_SW_SUPPORT_L8           1
#define LV_DRAW_SW_SUPPORT_AL88         1
#define LV_DRAW_SW_SUPPORT_A8           1
#define LV_DRAW_SW_SUPPORT_I1           1

/* ★ 复杂混合必须打开。
   官方 Demo 的 Kconfig 是 CONFIG_LV_DRAW_SW_COMPLEX=y。
   文字（带字形蒙版的混合）、圆角、圆、弧都走这条路径；
   关掉之后只剩最简的矩形填充，文字渲染会出问题。 */
#define LV_DRAW_SW_COMPLEX      1

/* 中间图层缓冲：官方 Demo 的 CONFIG_LV_DRAW_LAYER_SIMPLE_BUF_SIZE=24576。
   带透明度/文字会先在中间图层画好再合成；给 0 会退化成逐像素直画。 */
#define LV_DRAW_LAYER_SIMPLE_BUF_SIZE   (24 * 1024)

#define LV_DRAW_SW_SHADOW_ACCURACY      0

#define LV_USE_DRAW_VG_LITE     0

/*====================
   字体
 *====================*/
#define LV_FONT_MONTSERRAT_14   1
#define LV_FONT_MONTSERRAT_16   0
#define LV_FONT_MONTSERRAT_20   0

/* 自己生成的字体（components/ui/fonts/ 下的 .c 文件，由 tools/build_fonts.py 产出）。
   LVGL 会在 lv_font.h 里展开 LV_FONT_CUSTOM_DECLARE，所以这里只需列出符号名，
   不必自己 extern 声明，也别把 lvgl.h 拖进 lv_conf.h 造成循环包含。
   注意：本注释里不要出现"星号紧跟斜杠"的写法（例如 fonts 通配路径），
   GCC 会按「注释内出现注释起始符」报 -Werror=comment。 */
#define LV_FONT_CUSTOM_DECLARE                      \
    LV_FONT_DECLARE(lv_font_cn_12)                  \
    LV_FONT_DECLARE(lv_font_cn_lunar_9)             \
    LV_FONT_DECLARE(lv_font_cn_digits_46)

#define LV_FONT_DEFAULT         &lv_font_cn_12

/* 默认主题已关闭，LVGL 不会主动取用 LV_FONT_DEFAULT；
   真正的字体在 UI 代码里逐个对象设置 */

#define LV_FONT_FMT_TXT_LARGE   0   /* bitmap_index 20bit 足够 1MB 点阵 */
#define LV_USE_FONT_COMPRESSED  0   /* PLAIN 点阵，解码零开销 */

/*====================
   控件
 *====================*/
#define LV_USE_LABEL     1
#define LV_USE_IMAGE     1
#define LV_USE_LINE      1
#define LV_USE_ARC       0
#define LV_USE_BAR       1
#define LV_USE_BUTTON    1
#define LV_USE_BUTTONMATRIX 0
#define LV_USE_CANVAS    1
#define LV_USE_CHECKBOX  0
#define LV_USE_DROPDOWN  0
#define LV_USE_ROLLER    0
#define LV_USE_SLIDER    0
#define LV_USE_SWITCH    0
#define LV_USE_TABLE     0
#define LV_USE_TEXTAREA  0
#define LV_USE_TABVIEW   0
#define LV_USE_WIN       0
#define LV_USE_CHART     0
#define LV_USE_CALENDAR  0
#define LV_USE_KEYBOARD  0
#define LV_USE_LIST      0
#define LV_USE_MENU      0
#define LV_USE_MSGBOX    0
#define LV_USE_SPAN      0
#define LV_USE_SPINBOX   0
#define LV_USE_SPINNER   0
#define LV_USE_SCALE     0
#define LV_USE_ANIMIMG   0
#define LV_USE_LED       0
#define LV_USE_OBJ_ID    0
#define LV_USE_OBJ_PROPERTY 0

/*====================
   布局
 *====================*/
#define LV_USE_FLEX      1
#define LV_USE_GRID      0

/*====================
   特性开关（反射屏上没意义的全部关掉 *====================*/
#define LV_USE_ANIMATION        0   /* 时钟跳秒等改用定时器直接改文*/
#define LV_USE_SHADOW           0
#define LV_SHADOW_CACHE_SIZE    0
#define LV_USE_GRADIENT         0
#define LV_USE_BLEND_MODES      0   /* 不用 MULTIPLY/ADD 等混合模式 */
/* ★ 图层必须打开（默认是 1，我们之前误关了）。
   带透明度/蒙版的绘制（文字就是典型）会先在中间图层里渲染，
   再整体合成到屏幕缓冲。关掉之后文字渲染会退化成不完整的路径。
   注意 LV_DRAW_LAYER_SIMPLE_BUF_SIZE 只有在 LV_USE_LAYER=1 时才起作用。 */
#define LV_USE_LAYER            1
#define LV_USE_SNAPSHOT         0
#define LV_USE_OBSERVER         0
#define LV_USE_TRANSLATION      0
#define LV_USE_MATRIX           0
#define LV_USE_VECTOR_GRAPHIC   0
#define LV_USE_THORVEG           0
#define LV_USE_3DTEXTURE        0
#define LV_USE_FREETYPE         0   /* 用预生成点阵，不FreeType */
#define LV_USE_TINY_TTF         0
#define LV_USE_IMGFONT          0
#define LV_USE_FS_STDIO         0
#define LV_USE_FS_POSIX         0
#define LV_USE_FS_FATFS         0
#define LV_USE_FS_MEMFS         1
#define LV_FS_MEMFS_LETTER      'M'
#define LV_USE_LODEPNG          0
#define LV_USE_LIBPNG           0
#define LV_USE_BMP              0
#define LV_USE_TJPGD            0
#define LV_USE_GIF              0
#define LV_USE_QRCODE           0
#define LV_USE_BARCODE          0
#define LV_USE_FRAGMENT         0
#define LV_USE_FILE_EXPLORER    0
#define LV_USE_FONT_PLACEHOLDER 1   /* 缺字时画方块，便于发现漏*/

/*====================
   其它
 *====================*/
#define LV_USE_LOG      0
#define LV_USE_ASSERT_NULL          1
#define LV_USE_ASSERT_MALLOC        1
#define LV_USE_ASSERT_STYLE         0
#define LV_USE_ASSERT_MEM_INTEGRITY 0
#define LV_USE_ASSERT_OBJ           0
#define LV_USE_PERF_MONITOR     0
#define LV_USE_MEM_MONITOR      0
#define LV_USE_REFR_DEBUG       0

#define LV_USE_SYSMON           0
#define LV_USE_DEBUG            0
#define LV_USE_TEST             0
#define LV_USE_DEMO_WIDGETS     0
#define LV_USE_DEMO_BENCHMARK   0
#define LV_USE_DEMO_STRESS      0
#define LV_USE_DEMO_MUSIC       0

/* 未显式给出的开关，LVGL 会走 lv_conf_internal.h 的默认*/
#endif /* LV_CONF_H */

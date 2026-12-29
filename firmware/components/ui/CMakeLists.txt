# ---------------------------------------------------------------------------
#  UI 组件：LVGL 界面
#    ui.c         界面生命周期与刷新调度
#    ui_theme.c   配色/字高/间距常量与公共样式
#    view_*.c     三栏各自的视图
#    icons.c      单色图标（tools/build_icons.py 生成）
#    fonts/*.c    点阵字体（tools/build_fonts.py 生成）
# ---------------------------------------------------------------------------

set(UI_SRCS
    "avatar_voice.c"
    "icons_map.c"
    "ui.c"
    "ui_boot_progress.c"
    "ui_fonts.c"
    "ui_theme.c"
    "view_clock.c"
    "view_host.c"
    "view_schedule.c"
    "view_status.c"
    "view_voice_popup.c"
)

# 图标与字体是生成产物：存在才编入，方便在跑生成脚本之前先做集成编译
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/icons.c")
    list(APPEND UI_SRCS "icons.c")
else()
    message(STATUS "ui: icons.c 尚未生成（跑 tools/build_icons.py）")
endif()

# cn_12 / cn_lunar_9 / cn_digits_46 内置固件；cn_11/14/16/18b 从 SD 加载。
set(UI_FONT_SRCS
    "${CMAKE_CURRENT_LIST_DIR}/fonts/lv_font_cn_12.c"
    "${CMAKE_CURRENT_LIST_DIR}/fonts/lv_font_cn_lunar_9.c"
    "${CMAKE_CURRENT_LIST_DIR}/fonts/lv_font_cn_digits_46.c"
)

idf_component_register(
    SRCS ${UI_SRCS} ${UI_FONT_SRCS}
    INCLUDE_DIRS "include" "."
    REQUIRES
        bsp
        app_core
        lvgl
)

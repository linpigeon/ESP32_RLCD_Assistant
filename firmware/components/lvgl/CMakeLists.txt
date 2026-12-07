# ---------------------------------------------------------------------------
#  LVGL 组件
#
#  上游 LVGL v9.3 源码以 vendored 方式放在 components/lvgl/lvgl/ 下。
#  本文件只做一件事：把 LVGL 注册为 IDF 组件。
#
#  ★ lv_conf.h 全工程只有一份 ★
#      components/lvgl/lv_conf.h        ← 位于 lvgl 目录的上一级
#
#  【为什么放在这个位置】
#    LVGL 的 src/lv_conf_internal.h 按下面顺序找配置：
#      1. 定义了 LV_CONF_PATH              → 用它
#      2. __has_include("lv_conf.h") 命中  → 用那个
#      3. 否则回退 "../../lv_conf.h"
#    要命中第 2 条，lv_conf.h 必须出现在**编译该文件时的 include 搜索路径**里。
#    官方 env_support/cmake/esp.cmake 恰好把 ${LVGL_ROOT_DIR}/../ 放进
#    INCLUDE_DIRS，也就是 components/lvgl/ —— 所以把唯一那份放在这里，
#    第 2 条稳定命中。
#
#  【历史教训：以前为什么要维护两份、还要同步脚本】
#    早期把"给人编辑"的那份放在工程根目录，而 LVGL 实际读的是
#    components/lvgl/lvgl/lv_conf.h，于是必须靠 tools/sync_lv_conf.ps1
#    手工同步。改配置时经常只改一边，表现为"改了不生效"，
#    是本工程最难查的一类问题。现在只有一份，同步脚本已删除。
#
#  【为什么这里没有任何 target_* 命令】
#    IDF 解析组件依赖时会以**脚本模式**再次 include 本文件。该模式下
#    idf_component_register 被替换成空宏，而 target_compile_definitions /
#    include_directories / target_include_directories 这些真实 CMake 命令
#    仍会执行，直接报 "… command is not scriptable" 并让配置失败。
#    所以组件 CMakeLists 里**只能**用 idf_component_register() 传参。
#
#  【为什么不用官方 esp.cmake 的 demos/examples 分支】
#    它为 CONFIG_LV_BUILD_EXAMPLES / CONFIG_LV_USE_DEMO_* 准备了 GLOB
#    分支，而本工程已删除 examples/ 与 demos/ 的内容（省体积），
#    用不到那些逻辑，因此这里内联等价的注册代码，更透明。
# ---------------------------------------------------------------------------

set(LVGL_ROOT_DIR "${CMAKE_CURRENT_LIST_DIR}/lvgl")

if(NOT EXISTS "${LVGL_ROOT_DIR}/CMakeLists.txt")
    message(FATAL_ERROR
        "未找到 LVGL 源码：${LVGL_ROOT_DIR}\n"
        "请把 LVGL v9.3 源码放到 components/lvgl/lvgl/。")
endif()

if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/lv_conf.h")
    message(FATAL_ERROR
        "未找到 ${CMAKE_CURRENT_LIST_DIR}/lv_conf.h\n"
        "本工程要求 LVGL 配置有且只有一份，位于 components/lvgl/lv_conf.h。")
endif()

file(GLOB_RECURSE LVGL_SRCS
    "${LVGL_ROOT_DIR}/src/*.c"
    "${LVGL_ROOT_DIR}/src/*.cpp"
)

# 我们自己的 LVGL 内存后端（PSRAM 优先）。必须编进 liblvgl.a：
#   lv_mem.c 里引用 lv_malloc_core()，如果实现放在别的静态库里，
#   链接顺序（liblvgl.a 在 libbsp.a 之前）会导致 undefined reference。
list(APPEND LVGL_SRCS "${CMAKE_CURRENT_LIST_DIR}/lv_mem_psram.c")

idf_component_register(
    SRCS ${LVGL_SRCS}
    INCLUDE_DIRS
        "${LVGL_ROOT_DIR}"
        "${LVGL_ROOT_DIR}/src"
        "${CMAKE_CURRENT_LIST_DIR}"     # 使 lv_conf.h 可被 __has_include 命中
    REQUIRES
        esp_timer
    PRIV_REQUIRES
        freertos
        heap
)

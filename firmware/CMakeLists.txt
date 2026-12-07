# ============================================================================
#  ESP32-S3-RLCD-4.2 桌面天气 / 时钟 / 日程助手
#  平台：原生 ESP-IDF v6.1（不再使用 PlatformIO）
# ----------------------------------------------------------------------------
#  目录约定：
#    main/                 应用入口 (app_main) 与全局任务编排
#    components/bsp/       板级驱动：RLCD 显示、I2C、SHTC3、PCF85063、电池、按键
#    components/app_core/  服务层：WiFi、SNTP、和风天气、日程、状态中枢
#    components/ui/        LVGL 视图：三栏布局、主题、点阵字体
#    components/lvgl/      LVGL v9.3 源码（vendored，离线可构建）
#    components/json/      cJSON（vendored，IDF 6.1 已移除内置 json 组件）
#    lv_conf.h             全工程唯一的一份 LVGL 配置
#    tools/                开发期脚本（字体/图标生成、显示管线仿真、界面预览）
#
#  构建：
#    idf.py build
#    idf.py -p COM16 flash monitor
# ============================================================================

# IDF 6.1 要求 CMake >= 3.22（IDF 5.x 是 3.16）
cmake_minimum_required(VERSION 3.22)

set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/components"
)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

project(esp32_rlcd_assistant)

# ---------------------------------------------------------------------------
#  app_core 组件：状态中枢 + 服务层
#    app_state       全局状态（互斥锁保护，UI 的唯一数据源）
#    net_config      NVS 配置读写
#    net_services    Wi-Fi / SNTP / BLE
#    weather_client  和风天气拉取与解析（依赖 cJSON）
#    scheduler       日程存储与查询（NVS）
#    ical            设备端 .ics 解析 + RRULE 子集展开（SD 卡 calendar.ics → 日程）
#    json_mem        cJSON 分配器改到 PSRAM（避免日程 JSON 吃光内部 RAM 后 abort）
#    course_table    课表静态数据（tools/ics_to_schedule.py 生成，勿手改）
#    lunar           公历→农历换算 + 节日（右栏副标题与节日横幅用）
#    mqtt_client     极简 MQTT 3.1.1 客户端（lwIP socket，只订阅）
#    electricity     电费 MQTT 订阅任务（解析 JSON → app_state）
#    sd_log          运行日志落 SD 卡（轮转 + OTA 期间暂停）
#
#  依赖说明：REQUIRES 里的 `json` 不是 IDF 内置组件 —— IDF 6.1 已移除内置
#  cJSON，本工程把它作为 vendored 组件放在 components/json/ 下（见该目录的
#  CMakeLists.txt 说明）。组件名保持 `json`，与 IDF 5.x 时代的写法兼容。
# ---------------------------------------------------------------------------

set(APP_CORE_SRCS
    "app_state.c"
    "boot_trace.c"
    "electricity.c"
    "host_audio.c"
    "host_ble.c"
    "host_protocol.c"
    "host_udp.c"
    "ical.c"
    "json_mem.c"
    "log_capture.c"
    "lunar.c"
    "mqtt_client.c"
    "net_config.c"
    "net_services.c"
    "pm_ctl.c"
    "power_model.c"
    "power_source.c"
    "proactive_alert.c"
    "quota_client.c"
    "quota_config.c"
    "sd_log.c"
    "utodo_client.c"
    "voice_config.c"
    "voice_engine.c"
    "weather_client.c"
    "web_server.c"
)

# scheduler.c 单独维护；存在时才编入，方便分阶段验证
# power_model.c 已在上面 APP_CORE_SRCS 中，不要重复添加（否则同目标重复源文件）
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/scheduler.c")
    list(APPEND APP_CORE_SRCS "scheduler.c")
endif()

# 内置网页：由 tools/build_web.py 生成（web/index.html → gzip → C 数组）。
# 存在才编入 —— 没有它就只是一个"没有内置网页"的构建，而不是编译失败。
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/web_assets.c")
    list(APPEND APP_CORE_SRCS "web_assets.c")
endif()

# 课表数据：由 tools/ics_to_schedule.py 生成。
# 存在才编入，这样删掉它也只是一个"没有课表"的构建，而不是编译失败。
if(EXISTS "${CMAKE_CURRENT_LIST_DIR}/course_table.c")
    list(APPEND APP_CORE_SRCS "course_table.c")
endif()

idf_component_register(
    SRCS ${APP_CORE_SRCS}
    INCLUDE_DIRS "include"
    EMBED_FILES "assets/wake_wozai.wav" "assets/mamba_out.wav"
    REQUIRES
        bsp
        esp-opus
        esp_wifi
        esp_netif
        esp_event
        lwip
        nvs_flash
        bt
        esp_http_client
        esp_http_server
        app_update
        esp-tls
        mbedtls
        json
        esp_timer
        fatfs            # sd_log.c 用 esp_vfs_fat_info() 查剩余空间
    PRIV_REQUIRES
        esp-sr
)

# 不 REQUIRES ui：ui 已经 REQUIRES app_core，反向依赖会形成组件环。
# app_core 对 ui 的少量调用（秒显示/日程变更/手动刷新）走弱符号，
# UI 链接进来时自动覆盖；单独编译 app_core 时判空跳过。

# 让 Kconfig 里的默认 SSID/密码可见（见 Kconfig.projbuild）
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    APP_COMPONENT_NAME="app_core"
)

# 拦截 ESP-SR 2.6.1 libmultinet.a 的 rnnt_beams_add_to_finished / remove_finished，
# 修复 MultiNet7 在 finished 合并释放 path 后的跨核 UAF 竞态（见 voice_engine.c）
target_link_libraries(${COMPONENT_LIB} INTERFACE
    "-Wl,--wrap=rnnt_beams_add_to_finished"
    "-Wl,--wrap=rnnt_beams_remove_finished"
)

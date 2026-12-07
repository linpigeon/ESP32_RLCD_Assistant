# ---------------------------------------------------------------------------
#  cJSON 组件
#
#  为什么要把 cJSON 放进工程里（vendored）：
#    ESP-IDF 5.x 自带 `json` 组件（内部就是 cJSON），但 **IDF 6.1 已将其移除**，
#    既不作为组件存在，源码也不再随 framework 分发。
#    本工程用 cJSON 解析和风天气的 JSON 响应，因此把它作为普通组件内置：
#      · 离线可构建，不依赖 IDF Component Manager 联网拉取
#      · 版本固定，构建可复现
#
#  来源：ESP-IDF v5.5.5 的 components/json（cJSON 官方实现，MIT 许可）
#  只保留运行必需的 4 个文件，测试/模糊测试/构建样例均已剔除。
# ---------------------------------------------------------------------------

idf_component_register(
    SRCS
        "cJSON.c"
        "cJSON_Utils.c"
    INCLUDE_DIRS "."
)

# ---------------------------------------------------------------------------
#  主程序组件
# ---------------------------------------------------------------------------

idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES
        bsp
        app_core
        app_update
        espcoredump
        spi_flash
        ui
        lvgl
)

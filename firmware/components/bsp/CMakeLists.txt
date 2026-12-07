# ---------------------------------------------------------------------------
#  BSP 组件：板级驱动
#    display  4.2" RLCD (ST7305) + LVGL 显示/输入端口
#    i2c      I2C0 主机总线
#    shtc3    温湿度传感器
#    rtc      PCF85063 实时时钟
#    sdcard   Micro SD（1 位 SDMMC + FAT VFS）
#    battery  ADC 电池采集
#    button   KEY / BOOT 按键
# ---------------------------------------------------------------------------

set(BSP_SRCS
    "bsp_audio.c"
    "bsp_display.c"
    "bsp_lvgl.c"
    "bsp_text.c"
    "bsp_i2c.c"
    "bsp_shtc3.c"
    "bsp_rtc.c"
    "bsp_sdcard.c"
    "bsp_battery.c"
    "bsp_button.c"
)

idf_component_register(
    SRCS ${BSP_SRCS}
    INCLUDE_DIRS "include"
    REQUIRES
        esp_driver_gpio
        esp_driver_spi
        esp_lcd          # 显示传输层走 esp_lcd_panel_io_spi（与官方 Demo 一致）
        esp_driver_i2c
        esp_driver_i2s
        esp_codec_dev
        esp_adc
        esp_timer
        fatfs
        sdmmc
        esp_pm            # LVGL 渲染期间持 CPU 最高频锁（见 bsp_lvgl.c）
        lvgl
)

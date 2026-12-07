#include "power_source.h"

#include "esp_log.h"

#include "app_state.h"
#include "net_services.h"
#include "pm_ctl.h"

extern void ui_set_seconds_enabled(bool enabled) __attribute__((weak));

static const char *TAG = "psrc";
static bool s_save_mode;

static void apply_mode(void)
{
    pm_ctl_set_power_save(s_save_mode);
    net_wifi_set_ps_mode(s_save_mode);
    net_duty_set_enabled(s_save_mode);
    if (ui_set_seconds_enabled != NULL) {
        ui_set_seconds_enabled(!s_save_mode);
    }
    app_state_set_power_source(s_save_mode ? APP_SRC_BATTERY : APP_SRC_USB, s_save_mode);
    ESP_LOGW(TAG, "手动省电模式 → %s", s_save_mode ? "开启" : "关闭");
}

esp_err_t power_source_init(void)
{
    s_save_mode = false;
    apply_mode();
    ESP_LOGI(TAG, "电源模式：默认正常性能，省电只能手动开启");
    return ESP_OK;
}

void power_source_tick(void)
{
}

app_power_src_t power_source_get(void)
{
    return s_save_mode ? APP_SRC_BATTERY : APP_SRC_USB;
}

void power_source_override(int mode)
{
    if (mode == 2) {
        s_save_mode = !s_save_mode;
    } else {
        s_save_mode = mode == 1;
    }
    apply_mode();
}

void power_source_debug(int *trend_mv_out, int *decisions)
{
    if (trend_mv_out != NULL) {
        *trend_mv_out = 0;
    }
    if (decisions != NULL) {
        *decisions = 0;
    }
}

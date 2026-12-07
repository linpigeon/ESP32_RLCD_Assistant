#pragma once

#include "esp_err.h"
#include "app_state.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 默认正常性能；省电模式只允许手动切换，不检测 USB 插拔。 */
esp_err_t power_source_init(void);
void power_source_tick(void);

/** 兼容旧界面：手动省电时返回 APP_SRC_BATTERY，否则 APP_SRC_USB。 */
app_power_src_t power_source_get(void);

/** 0=正常模式，1=开启省电，2=在省电/正常之间切换。 */
void power_source_override(int mode);

void power_source_debug(int *trend_mv, int *decisions);

#ifdef __cplusplus
}
#endif

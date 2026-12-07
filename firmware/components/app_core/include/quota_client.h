#pragma once

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t quota_client_init(void);
void quota_client_reload(void);
void quota_client_refresh_now(void);
void quota_client_tick(void);

#ifdef __cplusplus
}
#endif

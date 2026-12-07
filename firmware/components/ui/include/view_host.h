#pragma once

#include <stdbool.h>

#include "app_state.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

void view_host_create(lv_obj_t *ai_parent, lv_obj_t *pc_parent);
void view_host_update(const app_host_t *host, bool force);
void view_host_update_local(const app_snapshot_t *snap, bool force);

#ifdef __cplusplus
}
#endif

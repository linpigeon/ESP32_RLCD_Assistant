#pragma once

#include <stdint.h>

#include "esp_err.h"
#include "host_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t host_udp_start(uint16_t port);

#ifdef __cplusplus
}
#endif

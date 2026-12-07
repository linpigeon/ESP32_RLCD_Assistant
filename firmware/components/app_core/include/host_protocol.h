#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HOST_PACKET_HEADER_SIZE  64
#define HOST_PACKET_MAX_SIZE     1024
#define HOST_PACKET_ACK_SIZE     12
#define HOST_UDP_DEFAULT_PORT    5005

#define HOST_STATUS_OK           0
#define HOST_STATUS_BAD_REQUEST  1
#define HOST_STATUS_AUTH         2
#define HOST_STATUS_REPLAY       3
#define HOST_STATUS_BUSY         4
#define HOST_STATUS_ERROR        5

/** 校验并应用一个 UDP/BLE 数据包；out_seq 用于构造 ACK。 */
esp_err_t host_protocol_handle_packet(const uint8_t *packet, size_t len, uint8_t *out_status,
                                      uint32_t *out_seq);

#ifdef __cplusplus
}
#endif

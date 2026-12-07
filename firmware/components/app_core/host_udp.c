#include "host_udp.h"

#include <errno.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "host_protocol.h"
#include "lwip/sockets.h"

static const char *TAG = "host_udp";
static TaskHandle_t s_task;
static int s_socket = -1;
static uint8_t s_packet[HOST_PACKET_MAX_SIZE];

static void write_le32(uint8_t *out, uint32_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
    out[2] = (uint8_t)(value >> 16);
    out[3] = (uint8_t)(value >> 24);
}

static void host_udp_task(void *arg)
{
    const uint16_t port = (uint16_t)(uintptr_t)arg;
    for (;;) {
        if (s_socket < 0) {
            s_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (s_socket < 0) {
                ESP_LOGE(TAG, "创建 UDP socket 失败");
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            struct sockaddr_in addr = {
                .sin_family = AF_INET,
                .sin_port = htons(port),
                .sin_addr.s_addr = htonl(INADDR_ANY),
            };
            if (bind(s_socket, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
                ESP_LOGE(TAG, "绑定 UDP %u 失败", (unsigned)port);
                close(s_socket);
                s_socket = -1;
                vTaskDelay(pdMS_TO_TICKS(1000));
                continue;
            }
            struct timeval timeout = { .tv_sec = 1, .tv_usec = 0 };
            (void)setsockopt(s_socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            ESP_LOGI(TAG, "主机 UDP 接口监听端口 %u", (unsigned)port);
        }

        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        const int n = recvfrom(s_socket, s_packet, sizeof(s_packet), 0,
                               (struct sockaddr *)&peer, &peer_len);
        if (n < 0) {
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                vTaskDelay(pdMS_TO_TICKS(20));
            }
            continue;
        }
        /* 丢弃非 EAH1 魔数或小于包头的报文且不回 ACK，避免被用于 UDP 反射放大 */
        if (n < HOST_PACKET_HEADER_SIZE ||
            s_packet[0] != 'E' || s_packet[1] != 'A' ||
            s_packet[2] != 'H' || s_packet[3] != '1') {
            continue;
        }
        uint8_t status = HOST_STATUS_ERROR;
        uint32_t seq = 0;
        (void)host_protocol_handle_packet(s_packet, (size_t)n, &status, &seq);
        uint8_t ack[HOST_PACKET_ACK_SIZE] = { 'E', 'A', 'K', '1' };
        write_le32(ack + 4, seq);
        ack[8] = status;
        ack[9] = ack[10] = ack[11] = 0;
        (void)sendto(s_socket, ack, sizeof(ack), 0, (struct sockaddr *)&peer, peer_len);
    }
}

esp_err_t host_udp_start(uint16_t port)
{
    if (s_task != NULL) {
        return ESP_OK;
    }
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        host_udp_task, "host_udp", 8192, (void *)(uintptr_t)port,
        4, &s_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ok != pdPASS) {
        ok = xTaskCreate(host_udp_task, "host_udp", 6144, (void *)(uintptr_t)port, 4, &s_task);
    }
    if (ok != pdPASS) {
        s_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

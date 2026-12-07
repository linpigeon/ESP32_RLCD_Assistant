/**
 * @file mqtt_client.c
 * @brief 极简 MQTT 3.1.1 客户端（lwIP socket，多主题订阅 + QoS 1 发布）。
 *
 * 报文格式参考 OASIS MQTT 3.1.1 规范第 2/3 章：
 *
 *   CONNECT   0x10 | 剩余长度 | "MQTT"(2+4) 4 flags keepalive(2) | clientid [user] [pass]
 *   CONNACK   0x20 | 2        | ack flags, return code
 *   SUBSCRIBE 0x82 | 剩余长度 | packet id(2) | topic(2+n) qos(1)
 *   SUBACK    0x90 | 剩余长度 | packet id(2) | 每个主题一个返回码
 *   PUBLISH   0x3x | 剩余长度 | topic(2+n) [packet id(2) 仅 QoS>0] | payload
 *   PUBACK    0x40 | 2        | packet id(2)
 *   PINGREQ   0xC0 | 0
 *   PINGRESP  0xD0 | 0
 *
 * ★ 剩余长度是 7 位一组的变长整数（最多 4 字节），不是固定 2 字节 ——
 *   这是手写 MQTT 最容易错的地方。
 *
 * ★ 本客户端订阅时请求 QoS 1，因此 broker 推过来的 PUBLISH 带 packet id，
 *   **必须回 PUBACK**，否则 broker 会一直重发（实测电费主题每 30 秒推一次，
 *   不回 ACK 会让重发堆积）。
 */

#include "mqtt_client.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <netdb.h>
#include <sys/select.h>
#include <sys/socket.h>

#include "boot_trace.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"

static const char *TAG = "mqtt";

#define CLIENT_SOCK_INVALID (-1)

struct mqtt_client {
    int      sock;
    uint16_t next_id;
    uint16_t keepalive_s;
    int64_t  last_rx_ms;
    int64_t  last_tx_ms;
    bool     subscribed;
    uint16_t pub_id;
    bool     puback_pending;
    bool     puback_seen;

    uint8_t  rx[MQTT_MAX_PACKET];      /**< 一个完整报文的缓冲（固定 2KB） */
    char     topic[MQTT_TOPIC_MAX];    /**< 当前 PUBLISH 的主题（带了 '\0'） */
};

/* ==========================================================================
 * 时间 / socket 小工具
 * ========================================================================== */
static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/** 等 socket 可读/可写，返回 true 表示就绪。 */
static bool wait_fd(int sock, bool for_write, int timeout_ms)
{
    if (timeout_ms < 0) {
        timeout_ms = 0;
    }
    fd_set set;
    FD_ZERO(&set);
    FD_SET(sock, &set);
    struct timeval tv = {
        .tv_sec = timeout_ms / 1000,
        .tv_usec = (timeout_ms % 1000) * 1000,
    };
    const int rc = select(sock + 1, for_write ? NULL : &set, for_write ? &set : NULL, NULL, &tv);
    return rc > 0;
}

/** 非阻塞 socket 上把 len 字节全部发出去。 */
static esp_err_t send_all(int sock, const uint8_t *buf, size_t len, int timeout_ms)
{
    size_t sent = 0;
    const int64_t deadline = now_ms() + timeout_ms;

    while (sent < len) {
        const int left = (int)(deadline - now_ms());
        if (left <= 0) {
            return ESP_ERR_TIMEOUT;
        }
        if (!wait_fd(sock, true, left)) {
            return ESP_ERR_TIMEOUT;
        }
        const ssize_t n = send(sock, buf + sent, len - sent, 0);
        if (n > 0) {
            sent += (size_t)n;
        } else if (errno != EWOULDBLOCK && errno != EAGAIN && errno != EINTR) {
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

/** 读满 n 字节（带总超时）。 */
static esp_err_t recv_exact(int sock, uint8_t *buf, size_t n, int timeout_ms)
{
    size_t got = 0;
    const int64_t deadline = now_ms() + timeout_ms;

    while (got < n) {
        const int left = (int)(deadline - now_ms());
        if (left <= 0) {
            return ESP_ERR_TIMEOUT;
        }
        if (!wait_fd(sock, false, left)) {
            return ESP_ERR_TIMEOUT;
        }
        const ssize_t r = recv(sock, buf + got, n - got, 0);
        if (r > 0) {
            got += (size_t)r;
        } else if (r == 0) {
            return ESP_FAIL;          /* 对端关闭 */
        } else if (errno != EWOULDBLOCK && errno != EAGAIN && errno != EINTR) {
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

/* ==========================================================================
 * 报文构造
 * ========================================================================== */

/** 把剩余长度编码成 1..4 字节变长整数，返回写入字节数。 */
static int put_varint(uint8_t *p, int value)
{
    int n = 0;
    do {
        uint8_t b = (uint8_t)(value & 0x7F);
        value >>= 7;
        if (value) {
            b |= 0x80;
        }
        p[n++] = b;
    } while (value);
    return n;
}

static int put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFF);
    return 2;
}

/** 写"长度 + 字符串"，返回写入字节数。 */
static int put_string(uint8_t *p, const char *s)
{
    const size_t len = strlen(s);
    int n = put_u16(p, (uint16_t)len);
    memcpy(p + n, s, len);
    return n + (int)len;
}

/**
 * 组 CONNECT。返回总长度；0 表示缓冲区不够。
 *
 * 连接标志位（规范 3.1.2.3）：
 *   bit1 Clean Session = 1（每次重连都重新订阅，不依赖 broker 保存的会话）
 *   bit7 用户名、bit6 密码（按是否提供置位）
 */
static int build_connect(uint8_t *buf, size_t cap, const mqtt_config_t *cfg,
                         const char *client_id, uint16_t keepalive)
{
    const bool has_user = cfg->user && cfg->user[0];
    /* 规范 3.1.2.9：User Name 标志为 0 时 Password 标志必须为 0，
       所以"只配了密码"时丢弃密码，而不是发出一个非法的 CONNECT。 */
    const bool has_pass = (cfg->pass && cfg->pass[0]) && has_user;

    uint8_t vh[16];
    int vn = 0;
    vn += put_string(vh + vn, "MQTT");       /* 协议名 */
    vh[vn++] = 4;                            /* 协议级别 4 = 3.1.1 */
    uint8_t flags = 0x02;                    /* Clean Session */
    if (has_user) {
        flags |= 0x80;
    }
    if (has_pass) {
        flags |= 0x40;
    }
    vh[vn++] = flags;
    vn += put_u16(vh + vn, keepalive);

    uint8_t payload[200];
    const size_t need = strlen(client_id) + 2 +
                        (has_user ? strlen(cfg->user) + 2 : 0) +
                        (has_pass ? strlen(cfg->pass) + 2 : 0);
    if (need > sizeof(payload)) {
        return 0;
    }
    int pn = put_string(payload, client_id);
    if (has_user) {
        pn += put_string(payload + pn, cfg->user);
    }
    if (has_pass) {
        pn += put_string(payload + pn, cfg->pass);
    }

    uint8_t body[220];
    if ((size_t)(vn + pn) > sizeof(body) || (size_t)(2 + 4 + vn + pn) > cap) {
        return 0;
    }
    memcpy(body, vh, (size_t)vn);
    memcpy(body + vn, payload, (size_t)pn);
    const int blen = vn + pn;

    int n = 0;
    buf[n++] = 0x10;
    n += put_varint(buf + n, blen);
    memcpy(buf + n, body, (size_t)blen);
    return n + blen;
}

/** 组 SUBSCRIBE（QoS 1）。 */
static int build_subscribe(uint8_t *buf, size_t cap, const char *topic, uint16_t packet_id)
{
    uint8_t body[160];
    int blen = put_u16(body, packet_id);
    blen += put_string(body + blen, topic);
    body[blen++] = 0x01;                     /* 请求 QoS 1 */

    if ((size_t)(blen + 4) > cap) {
        return 0;
    }
    int n = 0;
    buf[n++] = 0x82;                          /* type=8, flags=0b0010 */
    n += put_varint(buf + n, blen);
    memcpy(buf + n, body, (size_t)blen);
    return n + blen;
}

static int build_puback(uint8_t *buf, size_t cap, uint16_t packet_id)
{
    if (cap < 4) {
        return 0;
    }
    buf[0] = 0x40;
    buf[1] = 0x02;
    put_u16(buf + 2, packet_id);
    return 4;
}

/** 组 QoS 1、非 retained 的 PUBLISH。 */
static int build_publish(uint8_t *buf, size_t cap, const char *topic,
                         const void *payload, size_t len, uint16_t packet_id)
{
    const size_t topic_len = strlen(topic);
    const size_t body_len = 2 + topic_len + 2 + len;
    if (topic_len == 0 || topic_len >= MQTT_TOPIC_MAX || body_len > 0x0FFFFFFF ||
        (size_t)(1 + 4 + body_len) > cap) {
        return 0;
    }
    int n = 0;
    buf[n++] = 0x32;
    n += put_varint(buf + n, (int)body_len);
    n += put_string(buf + n, topic);
    n += put_u16(buf + n, packet_id);
    if (len > 0) {
        memcpy(buf + n, payload, len);
        n += (int)len;
    }
    return n;
}

/* ==========================================================================
 * 连接
 * ========================================================================== */
static int tcp_connect(const char *host, uint16_t port, int timeout_ms)
{
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    char port_str[8];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);

    struct addrinfo *res = NULL;
    const int gai = getaddrinfo(host, port_str, &hints, &res);
    if (gai != 0 || res == NULL) {
        ESP_LOGW(TAG, "DNS 解析失败: %s (%d)", host, gai);
        return CLIENT_SOCK_INVALID;
    }

    const int sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (sock < 0) {
        freeaddrinfo(res);
        ESP_LOGW(TAG, "socket() 失败 errno=%d", errno);
        return CLIENT_SOCK_INVALID;
    }

    /* 非阻塞 connect：lwIP 的 connect() 对不可达地址会卡很久，
       用 select 自己控超时，才能保证"8 秒连不上就重试"是真的。 */
    const int flags = fcntl(sock, F_GETFL, 0);
    fcntl(sock, F_SETFL, flags | O_NONBLOCK);

    const int rc = connect(sock, res->ai_addr, res->ai_addrlen);
    bool ok = (rc == 0);
    if (!ok && errno == EINPROGRESS) {
        if (wait_fd(sock, true, timeout_ms)) {
            int err = 0;
            socklen_t elen = sizeof(err);
            if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0) {
                ok = true;
            }
        }
    }
    freeaddrinfo(res);

    if (!ok) {
        ESP_LOGW(TAG, "连接 %s:%u 失败 errno=%d", host, (unsigned)port, errno);
        close(sock);
        return CLIENT_SOCK_INVALID;
    }
    return sock;
}

/**
 * @brief 读一个完整报文到 rx[]。
 *
 * 返回值语义严格区分“空闲超时”与“半包/协议错位”：
 *   - ESP_OK           读到完整报文
 *   - ESP_ERR_TIMEOUT  首字节前超时（未消费流中任何字节，可安全继续 poll）
 *   - ESP_FAIL         已消费部分字节后超时、变长编码非法、报文过大或对端断链
 *                      （TCP 流可能已错位，调用方必须关闭并重连）
 */
static esp_err_t read_packet(mqtt_client_t *c, int timeout_ms, uint8_t *ptype, int *plen)
{
    uint8_t hdr = 0;
    const esp_err_t herr = recv_exact(c->sock, &hdr, 1, timeout_ms);
    if (herr != ESP_OK) {
        return herr;
    }

    /* 首字节已读入：后续必须读完整包，预算不足时至少给 2 秒读完在途 TCP 分段 */
    const int body_budget = (timeout_ms > 2000) ? timeout_ms : 2000;
    const int64_t deadline = now_ms() + body_budget;

    /* 剩余长度：7 位一组，最多 4 字节（MQTT 3.1.1 §2.2.3：第 4 字节最高位必须为 0） */
    int len = 0;
    int mult = 1;
    bool varint_done = false;
    for (int i = 0; i < 4; i++) {
        uint8_t b = 0;
        const int left = (int)(deadline - now_ms());
        if (left <= 0 || recv_exact(c->sock, &b, 1, left) != ESP_OK) {
            return ESP_FAIL;
        }
        len += (b & 0x7F) * mult;
        if ((b & 0x80) == 0) {
            varint_done = true;
            break;
        }
        mult *= 128;
    }
    if (!varint_done) {
        ESP_LOGW(TAG, "MQTT 剩余长度变长编码超过 4 字节，断开重连");
        return ESP_FAIL;
    }

    if (len < 0 || (size_t)len > sizeof(c->rx)) {
        ESP_LOGW(TAG, "报文过大 (%d > %u)，断开重连", len, (unsigned)sizeof(c->rx));
        return ESP_FAIL;
    }
    if (len > 0) {
        const int left = (int)(deadline - now_ms());
        if (left <= 0 || recv_exact(c->sock, c->rx, (size_t)len, left) != ESP_OK) {
            return ESP_FAIL;
        }
    }

    c->last_rx_ms = now_ms();
    *ptype = hdr;
    *plen = len;
    return ESP_OK;
}

/** 等待匹配 sub_id 的 SUBACK；允许在 SUBACK 之前穿插到达的保留 PUBLISH/PUBACK/PINGRESP。 */
static esp_err_t wait_suback(mqtt_client_t *c, uint16_t sub_id, int64_t deadline)
{
    for (;;) {
        const int left = (int)(deadline - now_ms());
        if (left <= 0) {
            return ESP_ERR_TIMEOUT;
        }
        uint8_t type = 0;
        int plen = 0;
        const esp_err_t rerr = read_packet(c, left, &type, &plen);
        if (rerr != ESP_OK) {
            return rerr;
        }
        const uint8_t pkt = type >> 4;
        if (pkt == 9) {   /* SUBACK */
            if (plen < 3) {
                return ESP_FAIL;
            }
            const uint16_t ack_id = (uint16_t)((c->rx[0] << 8) | c->rx[1]);
            if (ack_id != sub_id) {
                return ESP_FAIL;
            }
            if (c->rx[2] == 0x80) {
                return ESP_ERR_NOT_ALLOWED;
            }
            return ESP_OK;
        }
        if (pkt == 3) {   /* 穿插的 PUBLISH（例如保留消息）：QoS 1 补回 PUBACK 后继续等 SUBACK */
            const uint8_t qos = (type >> 1) & 0x03;
            if (qos == 1 && plen >= 4) {
                const int tlen = (c->rx[0] << 8) | c->rx[1];
                if (tlen > 0 && 2 + tlen + 2 <= plen) {
                    const uint16_t pid = (uint16_t)((c->rx[2 + tlen] << 8) | c->rx[2 + tlen + 1]);
                    uint8_t ack[4];
                    if (build_puback(ack, sizeof(ack), pid) == 4) {
                        (void)send_all(c->sock, ack, sizeof(ack), 1000);
                    }
                }
            }
            continue;
        }
        if (pkt == 4 || pkt == 13) {   /* PUBACK / PINGRESP */
            continue;
        }
        ESP_LOGW(TAG, "等待 SUBACK 时收到意外报文 (type=0x%02x len=%d)", type, plen);
        return ESP_FAIL;
    }
}

/** 组一个随机后缀的 client id（配置为空时的兜底）。 */
static void make_client_id(char *out, size_t len)
{
    snprintf(out, len, "rlcd-%08x", (unsigned)esp_random());
}

esp_err_t mqtt_client_connect(mqtt_client_t *c, const mqtt_config_t *cfg, int timeout_ms)
{
    if (c == NULL || cfg == NULL || cfg->host == NULL || cfg->topic == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (strlen(cfg->topic) >= MQTT_TOPIC_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    mqtt_client_close(c);

    /* TCP 连接用调用方给的预算；握手（CONNACK + SUBACK）另给 5 秒，
       否则慢网络下 TCP 花掉大半预算，握手会"无谓地"超时。 */
    int64_t deadline = now_ms() + timeout_ms;
    char client_id[MQTT_CLIENT_ID_MAX];
    if (cfg->client_id && cfg->client_id[0]) {
        (void)strlcpy(client_id, cfg->client_id, sizeof(client_id));
    } else {
        make_client_id(client_id, sizeof(client_id));
    }

    const int sock = tcp_connect(cfg->host, cfg->port, timeout_ms);
    if (sock == CLIENT_SOCK_INVALID) {
        return ESP_FAIL;
    }
    c->sock = sock;
    c->next_id = 1;
    c->keepalive_s = cfg->keepalive_s ? cfg->keepalive_s : 60;
    c->last_rx_ms = now_ms();
    c->last_tx_ms = c->last_rx_ms;
    c->subscribed = false;
    c->pub_id = 0;
    c->puback_pending = false;
    c->puback_seen = false;

    /* 握手预算从 TCP 建好之后重新算，别让慢网络把 TCP 的时间算到握手里 */
    deadline = now_ms() + 5000;

    /* --- CONNECT → CONNACK ---------------------------------------------- */
    uint8_t buf[384];
    const int n = build_connect(buf, sizeof(buf), cfg, client_id, c->keepalive_s);
    if (n == 0) {
        ESP_LOGE(TAG, "CONNECT 组包失败（client id 太长？）");
        mqtt_client_close(c);
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = send_all(c->sock, buf, (size_t)n, (int)(deadline - now_ms()));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "发送 CONNECT 失败 (%s)", esp_err_to_name(err));
        mqtt_client_close(c);
        return err;
    }

    uint8_t type = 0;
    int plen = 0;
    const esp_err_t cerr = read_packet(c, (int)(deadline - now_ms()), &type, &plen);
    if (cerr != ESP_OK) {
        ESP_LOGW(TAG, "等 CONNACK 超时/断链");
        mqtt_client_close(c);
        return cerr;
    }
    if ((type >> 4) != 2 || plen < 2) {
        ESP_LOGW(TAG, "不是 CONNACK (type=0x%02x len=%d)", type, plen);
        mqtt_client_close(c);
        return ESP_FAIL;
    }
    if (c->rx[1] != 0) {
        /* 1=版本不支持 2=client id 被拒 4=用户名密码错 5=未授权 */
        ESP_LOGW(TAG, "CONNACK 拒绝，返回码 %u", (unsigned)c->rx[1]);
        mqtt_client_close(c);
        return ESP_FAIL;
    }

    /* --- SUBSCRIBE → SUBACK --------------------------------------------- */
    const uint16_t sub_id = c->next_id++;
    const int sn = build_subscribe(buf, sizeof(buf), cfg->topic, sub_id);
    if (sn == 0) {
        mqtt_client_close(c);
        return ESP_ERR_INVALID_ARG;
    }
    err = send_all(c->sock, buf, (size_t)sn, (int)(deadline - now_ms()));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "发送 SUBSCRIBE 失败");
        mqtt_client_close(c);
        return err;
    }

    const esp_err_t serr = wait_suback(c, sub_id, deadline);
    if (serr != ESP_OK) {
        if (serr == ESP_ERR_NOT_ALLOWED) {
            ESP_LOGW(TAG, "broker 拒绝订阅 %s", cfg->topic);
        } else {
            ESP_LOGW(TAG, "等 SUBACK 失败 (%s)", esp_err_to_name(serr));
        }
        mqtt_client_close(c);
        return (serr == ESP_ERR_NOT_ALLOWED) ? ESP_FAIL : serr;
    }

    c->subscribed = true;
    c->last_rx_ms = now_ms();
    ESP_LOGI(TAG, "已连接 %s:%u，订阅 %s (QoS1)", cfg->host, (unsigned)cfg->port, cfg->topic);
    boot_trace_log("MQTT", "连接并订阅成功");
    return ESP_OK;
}

esp_err_t mqtt_client_subscribe(mqtt_client_t *c, const char *topic, int timeout_ms)
{
    if (c == NULL || c->sock == CLIENT_SOCK_INVALID || !c->subscribed ||
        topic == NULL || topic[0] == '\0' || strlen(topic) >= MQTT_TOPIC_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t buf[384];
    const uint16_t sub_id = c->next_id++;
    if (c->next_id == 0) {
        c->next_id = 1;
    }
    const int n = build_subscribe(buf, sizeof(buf), topic, sub_id);
    if (n == 0) {
        return ESP_ERR_INVALID_SIZE;
    }
    const int64_t deadline = now_ms() + timeout_ms;
    esp_err_t err = send_all(c->sock, buf, (size_t)n, timeout_ms);
    if (err != ESP_OK) {
        return err;
    }
    c->last_tx_ms = now_ms();

    const esp_err_t serr = wait_suback(c, sub_id, deadline);
    if (serr == ESP_ERR_NOT_ALLOWED) {
        ESP_LOGW(TAG, "broker 拒绝订阅 %s", topic);
        return ESP_ERR_NOT_ALLOWED;
    }
    if (serr != ESP_OK) {
        return serr;
    }
    ESP_LOGI(TAG, "追加订阅 %s (QoS1)", topic);
    return ESP_OK;
}

esp_err_t mqtt_client_publish(mqtt_client_t *c, const char *topic,
                              const void *payload, size_t len,
                              int timeout_ms, uint16_t *out_packet_id)
{
    if (c == NULL || c->sock == CLIENT_SOCK_INVALID || topic == NULL ||
        (payload == NULL && len > 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    /* 调用方负责串行查询；重试会替换待确认包号，旧 PUBACK 自动忽略。 */
    uint8_t buf[640];
    const uint16_t packet_id = c->next_id++;
    if (c->next_id == 0) {
        c->next_id = 1;
    }
    const int n = build_publish(buf, sizeof(buf), topic, payload, len, packet_id);
    if (n == 0) {
        return ESP_ERR_INVALID_SIZE;
    }
    const esp_err_t err = send_all(c->sock, buf, (size_t)n, timeout_ms);
    if (err != ESP_OK) {
        return err;
    }
    c->last_tx_ms = now_ms();
    c->pub_id = packet_id;
    c->puback_pending = true;
    c->puback_seen = false;
    if (out_packet_id != NULL) {
        *out_packet_id = packet_id;
    }
    return ESP_OK;
}

bool mqtt_client_puback_received(const mqtt_client_t *c, uint16_t packet_id)
{
    return c != NULL && packet_id != 0 && c->pub_id == packet_id && c->puback_seen;
}

/* ==========================================================================
 * 收包
 * ========================================================================== */
esp_err_t mqtt_client_poll(mqtt_client_t *c, int timeout_ms,
                           mqtt_msg_cb_t cb, void *user)
{
    if (c == NULL || c->sock == CLIENT_SOCK_INVALID) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t type = 0;
    int plen = 0;
    const esp_err_t rerr = read_packet(c, timeout_ms, &type, &plen);
    if (rerr != ESP_OK) {
        return rerr;
    }

    switch (type >> 4) {
    case 3: {   /* PUBLISH */
        if (plen < 2) {
            return ESP_FAIL;
        }
        const int tlen = (c->rx[0] << 8) | c->rx[1];
        if (tlen <= 0 || 2 + tlen > plen || (size_t)tlen >= sizeof(c->topic)) {
            return ESP_FAIL;
        }
        memcpy(c->topic, c->rx + 2, (size_t)tlen);
        c->topic[tlen] = '\0';

        int off = 2 + tlen;
        const int qos = (type >> 1) & 0x03;
        if (qos > 0) {
            if (off + 2 > plen) {
                return ESP_FAIL;
            }
            const uint16_t pid = (uint16_t)((c->rx[off] << 8) | c->rx[off + 1]);
            off += 2;

            uint8_t ack[4];
            const int an = build_puback(ack, sizeof(ack), pid);
            if (an > 0) {
                (void)send_all(c->sock, ack, (size_t)an, 1000);
                c->last_tx_ms = now_ms();
            }
        }

        if (cb) {
            cb(c->topic, c->rx + off, plen - off, user);
        }
        return ESP_OK;
    }

    case 4:     /* PUBACK：确认最近一次 QoS 1 发布 */
        if (plen >= 2) {
            const uint16_t pid = (uint16_t)((c->rx[0] << 8) | c->rx[1]);
            if (c->puback_pending && c->pub_id == pid) {
                c->puback_pending = false;
                c->puback_seen = true;
            }
        }
        return ESP_OK;

    case 13:    /* PINGRESP：keepalive 得到回应，last_rx 已在 read_packet 里更新 */
        return ESP_OK;

    default:    /* SUBACK 重发之类：忽略 */
        return ESP_OK;
    }
}

esp_err_t mqtt_client_ping(mqtt_client_t *c)
{
    if (c == NULL || c->sock == CLIENT_SOCK_INVALID) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t ping[2] = { 0xC0, 0x00 };
    const esp_err_t err = send_all(c->sock, ping, sizeof(ping), 2000);
    if (err == ESP_OK) {
        c->last_tx_ms = now_ms();
    }
    return err;
}

void mqtt_client_close(mqtt_client_t *c)
{
    if (c == NULL) {
        return;
    }
    if (c->sock != CLIENT_SOCK_INVALID) {
        const uint8_t disc[2] = { 0xE0, 0x00 };
        (void)send_all(c->sock, disc, sizeof(disc), 200);
        close(c->sock);
        c->sock = CLIENT_SOCK_INVALID;
    }
    c->subscribed = false;
    c->pub_id = 0;
    c->puback_pending = false;
    c->puback_seen = false;
}

int64_t mqtt_client_last_rx_ms(const mqtt_client_t *c)
{
    return (c == NULL) ? 0 : c->last_rx_ms;
}

/* ==========================================================================
 * 生命周期
 * ========================================================================== */
mqtt_client_t *mqtt_client_new(void)
{
    /* ★ 整个客户端（含 8KB 接收缓冲）优先放 PSRAM。
     *
     * 大缓冲是**常驻**的：若放内部 RAM，可能挤占和风天气 TLS 握手所需内存。
     * 接收缓冲只由 CPU 读写、没有 DMA 约束，放 PSRAM 完全没问题。 */
    mqtt_client_t *c = heap_caps_calloc(1, sizeof(mqtt_client_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (c == NULL) {                    /* PSRAM 不可用时退回内部 RAM */
        c = calloc(1, sizeof(mqtt_client_t));
    }
    if (c == NULL) {
        return NULL;
    }
    c->sock = CLIENT_SOCK_INVALID;
    return c;
}

void mqtt_client_free(mqtt_client_t *c)
{
    if (c == NULL) {
        return;
    }
    mqtt_client_close(c);
    free(c);
}

#include "host_protocol.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "app_state.h"
#include "cJSON.h"
#include "esp_heap_caps.h"
#include "mbedtls/md.h"
#include "net_services.h"
#include "pm_ctl.h"
#include "psa/crypto.h"
#include "web_server.h"

#define HOST_MAGIC0 'E'
#define HOST_MAGIC1 'A'
#define HOST_MAGIC2 'H'
#define HOST_MAGIC3 '1'

static uint16_t read_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t read_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool session_to_hex(const uint8_t *raw, char out[HOST_SESSION_LEN])
{
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < 16; i++) {
        out[i * 2] = hex[raw[i] >> 4];
        out[i * 2 + 1] = hex[raw[i] & 0x0f];
    }
    out[HOST_SESSION_LEN - 1] = '\0';
    return true;
}

static bool patch_percent(const cJSON *obj, const char *key, bool *valid, float *value)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (v == NULL) {
        return true;
    }
    if (cJSON_IsNull(v)) {
        *valid = false;
        *value = 0.0f;
        return true;
    }
    if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) ||
        v->valuedouble < 0.0 || v->valuedouble > 100.0) {
        return false;
    }
    *valid = true;
    *value = (float)v->valuedouble;
    return true;
}

static bool patch_nonneg_float(const cJSON *obj, const char *key, bool *valid, float *value)
{
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (v == NULL) {
        return true;
    }
    if (cJSON_IsNull(v)) {
        *valid = false;
        *value = 0.0f;
        return true;
    }
    if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) ||
        v->valuedouble < 0.0 || v->valuedouble > 1e9) {
        return false;
    }
    *valid = true;
    *value = (float)v->valuedouble;
    return true;
}

static void copy_utf8_trunc(char *dst, size_t cap, const char *src);

static bool agent_state_valid(const char *state)
{
    static const char *const states[] = { "idle", "working", "waiting_approval", "completed" };
    for (size_t i = 0; i < sizeof(states) / sizeof(states[0]); i++) {
        if (strcmp(state, states[i]) == 0) {
            return true;
        }
    }
    return false;
}

static bool patch_provider(const cJSON *providers, const char *key, app_host_provider_t *provider)
{
    const cJSON *obj = cJSON_GetObjectItemCaseSensitive(providers, key);
    if (obj == NULL) {
        return true;
    }
    if (cJSON_IsNull(obj)) {
        memset(provider, 0, sizeof(*provider));
        return true;
    }
    if (!cJSON_IsObject(obj)) {
        return false;
    }

    bool ratio_dirty = false;
    const cJSON *remaining = cJSON_GetObjectItemCaseSensitive(obj, "remaining");
    if (cJSON_IsNull(remaining)) {
        provider->known = false;
        provider->remaining = 0.0f;
        ratio_dirty = true;
    } else if (remaining != NULL) {
        if (!cJSON_IsNumber(remaining) || !isfinite(remaining->valuedouble) ||
            remaining->valuedouble < 0.0 || remaining->valuedouble > 1e12) {
            return false;
        }
        provider->known = true;
        provider->remaining = (float)remaining->valuedouble;
        ratio_dirty = true;
    }

    const cJSON *total = cJSON_GetObjectItemCaseSensitive(obj, "total");
    if (cJSON_IsNull(total)) {
        provider->total_known = false;
        provider->total = 0.0f;
        ratio_dirty = true;
    } else if (total != NULL) {
        if (!cJSON_IsNumber(total) || !isfinite(total->valuedouble) ||
            total->valuedouble < 0.0 || total->valuedouble > 1e12) {
            return false;
        }
        provider->total_known = true;
        provider->total = (float)total->valuedouble;
        ratio_dirty = true;
    }

    const cJSON *percent = cJSON_GetObjectItemCaseSensitive(obj, "percent");
    if (percent != NULL) {
        if (!patch_percent(obj, "percent", &provider->percent_valid, &provider->percent)) {
            return false;
        }
    } else if (ratio_dirty) {
        provider->percent_valid = provider->known && provider->total_known && provider->total > 0.0f;
        if (provider->percent_valid) {
            provider->percent = provider->remaining * 100.0f / provider->total;
            if (provider->percent > 100.0f) {
                provider->percent = 100.0f;
            }
        } else {
            provider->percent = 0.0f;
        }
    }

    const cJSON *unit = cJSON_GetObjectItemCaseSensitive(obj, "unit");
    if (unit != NULL) {
        if (!cJSON_IsString(unit) || unit->valuestring == NULL) {
            return false;
        }
        const size_t len = strlen(unit->valuestring);
        if (len == 0 || len >= HOST_UNIT_LEN) {
            return false;
        }
        (void)snprintf(provider->unit, sizeof(provider->unit), "%s", unit->valuestring);
    }
    const cJSON *reset_at = cJSON_GetObjectItemCaseSensitive(obj, "reset_at");
    if (cJSON_IsNull(reset_at)) {
        provider->reset_at = 0;
    } else if (reset_at != NULL) {
        if (!cJSON_IsNumber(reset_at) || !isfinite(reset_at->valuedouble) ||
            reset_at->valuedouble < 0.0 || reset_at->valuedouble > 9007199254740991.0 ||
            reset_at->valuedouble != (double)(int64_t)reset_at->valuedouble) {
            return false;
        }
        provider->reset_at = (int64_t)reset_at->valuedouble;
    }
    const cJSON *astate = cJSON_GetObjectItemCaseSensitive(obj, "agent_state");
    if (cJSON_IsNull(astate)) {
        provider->agent_state[0] = '\0';
    } else if (astate != NULL) {
        if (!cJSON_IsString(astate) || astate->valuestring == NULL ||
            !agent_state_valid(astate->valuestring)) {
            return false;
        }
        (void)snprintf(provider->agent_state, sizeof(provider->agent_state), "%s", astate->valuestring);
    }
    const cJSON *adetail = cJSON_GetObjectItemCaseSensitive(obj, "agent_detail");
    if (cJSON_IsNull(adetail)) {
        provider->agent_detail[0] = '\0';
    } else if (adetail != NULL) {
        if (!cJSON_IsString(adetail) || adetail->valuestring == NULL) {
            return false;
        }
        copy_utf8_trunc(provider->agent_detail, sizeof(provider->agent_detail), adetail->valuestring);
    }
    return true;
}

static bool parse_view(uint8_t value, app_host_view_t *view)
{
    switch (value) {
    case 0: return true;
    case 1: *view = HOST_VIEW_OVERVIEW; return true;
    case 2: *view = HOST_VIEW_RESOURCES; return true;
    case 3: *view = HOST_VIEW_QUOTAS; return true;
    case 4: *view = HOST_VIEW_AI; return true;
    case 5: *view = HOST_VIEW_MEDIA; return true;
    default: return false;
    }
}

static bool ai_state_valid(const char *state)
{
    static const char *const states[] = { "idle", "listening", "thinking", "speaking", "error" };
    for (size_t i = 0; i < sizeof(states) / sizeof(states[0]); i++) {
        if (strcmp(state, states[i]) == 0) {
            return true;
        }
    }
    return false;
}

static void copy_utf8_trunc(char *dst, size_t cap, const char *src)
{
    if (dst == NULL || cap == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t i = 0;
    while (src[i] != '\0') {
        const unsigned char c = (unsigned char)src[i];
        size_t n = 1;
        if ((c & 0xE0) == 0xC0) n = 2;
        else if ((c & 0xF0) == 0xE0) n = 3;
        else if ((c & 0xF8) == 0xF0) n = 4;
        if (i + n >= cap) break;
        for (size_t k = 0; k < n; k++) dst[i + k] = src[i + k];
        i += n;
    }
    dst[i] = '\0';
}

static bool patch_media_text(const cJSON *obj, const char *key, char *out, size_t cap)
{
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(obj, key);
    if (cJSON_IsNull(value)) {
        out[0] = '\0';
        return true;
    }
    if (value == NULL) {
        return true;
    }
    if (!cJSON_IsString(value) || value->valuestring == NULL || strlen(value->valuestring) >= cap) {
        return false;
    }
    (void)snprintf(out, cap, "%s", value->valuestring);
    return true;
}

static bool patch_media(const cJSON *root, app_host_media_t *media)
{
    const cJSON *obj = cJSON_GetObjectItemCaseSensitive(root, "media");
    if (obj == NULL) {
        return true;
    }
    if (cJSON_IsNull(obj)) {
        memset(media, 0, sizeof(*media));
        return true;
    }
    if (!cJSON_IsObject(obj)) {
        return false;
    }
    if (!patch_media_text(obj, "title", media->title, sizeof(media->title)) ||
        !patch_media_text(obj, "artist", media->artist, sizeof(media->artist)) ||
        !patch_media_text(obj, "source", media->source, sizeof(media->source)) ||
        !patch_media_text(obj, "state", media->state, sizeof(media->state))) {
        return false;
    }
    if (media->state[0] != '\0' && strcmp(media->state, "playing") != 0 &&
        strcmp(media->state, "paused") != 0 && strcmp(media->state, "stopped") != 0) {
        return false;
    }
    media->valid = true;
    return true;
}

static esp_err_t apply_json(cJSON *root, const char session_id[HOST_SESSION_LEN],
                            uint32_t seq, uint8_t view, uint8_t *out_status)
{
    if (!cJSON_IsObject(root)) {
        *out_status = HOST_STATUS_BAD_REQUEST;
        return ESP_ERR_INVALID_ARG;
    }
    app_host_t *next = heap_caps_malloc(sizeof(*next), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (next == NULL) {
        next = heap_caps_malloc(sizeof(*next), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (next == NULL) {
        *out_status = HOST_STATUS_ERROR;
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = app_state_host_snapshot(next);
    if (err != ESP_OK) {
        heap_caps_free(next);
        *out_status = HOST_STATUS_BUSY;
        return err;
    }
    (void)snprintf(next->session_id, sizeof(next->session_id), "%s", session_id);
    next->seq = seq;
    if (!parse_view(view, &next->view)) {
        heap_caps_free(next);
        *out_status = HOST_STATUS_BAD_REQUEST;
        return ESP_ERR_INVALID_ARG;
    }

    const cJSON *hostname = cJSON_GetObjectItemCaseSensitive(root, "hostname");
    if (hostname != NULL) {
        if (!cJSON_IsString(hostname) || hostname->valuestring == NULL) {
            heap_caps_free(next);
            *out_status = HOST_STATUS_BAD_REQUEST;
            return ESP_ERR_INVALID_ARG;
        }
        const size_t n = strlen(hostname->valuestring);
        if (n == 0 || n >= HOST_NAME_LEN) {
            heap_caps_free(next);
            *out_status = HOST_STATUS_BAD_REQUEST;
            return ESP_ERR_INVALID_ARG;
        }
        (void)snprintf(next->hostname, sizeof(next->hostname), "%s", hostname->valuestring);
    } else if (next->hostname[0] == '\0') {
        (void)snprintf(next->hostname, sizeof(next->hostname), "PC");
    }

    bool valid = true;
    const cJSON *resources = cJSON_GetObjectItemCaseSensitive(root, "resources");
    if (resources != NULL) {
        valid = cJSON_IsObject(resources) &&
                patch_percent(resources, "cpu_percent", &next->cpu_valid, &next->cpu_percent) &&
                patch_percent(resources, "memory_percent", &next->memory_valid, &next->memory_percent) &&
                patch_percent(resources, "gpu_percent", &next->gpu_valid, &next->gpu_percent) &&
                patch_nonneg_float(resources, "net_up_kbps", &next->net_up_valid, &next->net_up_kbps) &&
                patch_nonneg_float(resources, "net_down_kbps", &next->net_down_valid, &next->net_down_kbps);
    }
    const cJSON *providers = cJSON_GetObjectItemCaseSensitive(root, "providers");
    if (providers != NULL) {
        valid = valid && cJSON_IsObject(providers) &&
                patch_provider(providers, "kimi", &next->kimi) &&
                patch_provider(providers, "kimi_5h", &next->kimi_5h) &&
                patch_provider(providers, "deepseek", &next->deepseek) &&
                patch_provider(providers, "gemini", &next->gemini) &&
                patch_provider(providers, "gemini_5h", &next->gemini_5h);
        if (valid) {
            const cJSON *pref = cJSON_GetObjectItemCaseSensitive(providers, "preferred");
            if (cJSON_IsString(pref) && pref->valuestring != NULL) {
                if (strcmp(pref->valuestring, "gemini") == 0 || strcmp(pref->valuestring, "kimi") == 0) {
                    (void)snprintf(next->preferred_quota, sizeof(next->preferred_quota), "%s", pref->valuestring);
                } else {
                    valid = false;
                }
            }
        }
    }
    const cJSON *agent = cJSON_GetObjectItemCaseSensitive(root, "agent");
    if (agent != NULL) {
        if (!cJSON_IsObject(agent)) {
            valid = false;
        } else {
            const cJSON *aname = cJSON_GetObjectItemCaseSensitive(agent, "name");
            if (cJSON_IsNull(aname)) {
                next->agent_name[0] = '\0';
            } else if (aname != NULL) {
                if (!cJSON_IsString(aname) || aname->valuestring == NULL) {
                    valid = false;
                } else {
                    copy_utf8_trunc(next->agent_name, sizeof(next->agent_name), aname->valuestring);
                }
            }
            const cJSON *astate = cJSON_GetObjectItemCaseSensitive(agent, "state");
            if (astate != NULL) {
                if (!cJSON_IsString(astate) || astate->valuestring == NULL ||
                    !agent_state_valid(astate->valuestring)) {
                    valid = false;
                } else {
                    (void)snprintf(next->agent_state, sizeof(next->agent_state), "%s", astate->valuestring);
                    next->agent_valid = true;
                }
            }
            const cJSON *adetail = cJSON_GetObjectItemCaseSensitive(agent, "detail");
            if (cJSON_IsNull(adetail)) {
                next->agent_detail[0] = '\0';
            } else if (adetail != NULL) {
                if (!cJSON_IsString(adetail) || adetail->valuestring == NULL) {
                    valid = false;
                } else {
                    copy_utf8_trunc(next->agent_detail, sizeof(next->agent_detail), adetail->valuestring);
                }
            }
        }
    }
    const cJSON *ai = cJSON_GetObjectItemCaseSensitive(root, "ai");
    if (ai != NULL) {
        if (!cJSON_IsObject(ai)) {
            valid = false;
        } else {
            const cJSON *state = cJSON_GetObjectItemCaseSensitive(ai, "state");
            if (state != NULL) {
                if (!cJSON_IsString(state) || state->valuestring == NULL ||
                    !ai_state_valid(state->valuestring)) {
                    valid = false;
                } else {
                    (void)snprintf(next->ai_state, sizeof(next->ai_state), "%s", state->valuestring);
                }
            }
            const cJSON *message = cJSON_GetObjectItemCaseSensitive(ai, "message");
            if (cJSON_IsNull(message)) {
                next->ai_message[0] = '\0';
            } else if (message != NULL) {
                if (!cJSON_IsString(message) || message->valuestring == NULL ||
                    strlen(message->valuestring) >= HOST_AI_MESSAGE_LEN) {
                    valid = false;
                } else {
                    (void)snprintf(next->ai_message, sizeof(next->ai_message), "%s", message->valuestring);
                }
            }
        }
    }
    valid = valid && patch_media(root, &next->media);
    if (!valid) {
        heap_caps_free(next);
        *out_status = HOST_STATUS_BAD_REQUEST;
        return ESP_ERR_INVALID_ARG;
    }

    err = app_state_host_commit(next);
    heap_caps_free(next);
    if (err == ESP_ERR_INVALID_STATE) {
        *out_status = HOST_STATUS_REPLAY;
    } else if (err != ESP_OK) {
        *out_status = HOST_STATUS_BUSY;
    } else {
        *out_status = HOST_STATUS_OK;
        pm_ctl_activity_ping(150);
        net_host_activity(500);
    }
    return err;
}

esp_err_t host_protocol_handle_packet(const uint8_t *packet, size_t len, uint8_t *out_status,
                                      uint32_t *out_seq)
{
    if (out_status == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_status = HOST_STATUS_ERROR;
    if (out_seq != NULL) {
        *out_seq = 0;
    }
    if (packet == NULL || len < HOST_PACKET_HEADER_SIZE + 1 || len > HOST_PACKET_MAX_SIZE ||
        packet[0] != HOST_MAGIC0 || packet[1] != HOST_MAGIC1 ||
        packet[2] != HOST_MAGIC2 || packet[3] != HOST_MAGIC3 ||
        packet[4] != 1 || packet[5] != 0 || read_le16(packet + 6) != HOST_PACKET_HEADER_SIZE) {
        *out_status = HOST_STATUS_BAD_REQUEST;
        return ESP_ERR_INVALID_ARG;
    }

    const uint32_t seq = read_le32(packet + 24);
    const uint16_t payload_len = read_le16(packet + 28);
    if (out_seq != NULL) {
        *out_seq = seq;
    }
    if (seq == 0 || payload_len == 0 || len != HOST_PACKET_HEADER_SIZE + payload_len) {
        *out_status = HOST_STATUS_BAD_REQUEST;
        return ESP_ERR_INVALID_ARG;
    }

    const char *token = NULL;
    esp_err_t err = web_server_admin_token(&token);
    if (err != ESP_OK || token == NULL) {
        *out_status = HOST_STATUS_BUSY;
        return err != ESP_OK ? err : ESP_ERR_INVALID_STATE;
    }
    const size_t signed_len = 32 + payload_len;
    /* 硬件 SHA DMA 严禁触碰 PSRAM：signed_data 与 tag 均强制分配在内部 DRAM（<= 1056 B） */
    uint8_t *dram_buf = heap_caps_malloc(signed_len + 32, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (dram_buf == NULL) {
        *out_status = HOST_STATUS_ERROR;
        return ESP_ERR_NO_MEM;
    }
    uint8_t *signed_data = dram_buf;
    uint8_t *tag = dram_buf + signed_len;
    memcpy(signed_data, packet, 32);
    memcpy(signed_data + 32, packet + HOST_PACKET_HEADER_SIZE, payload_len);
    psa_status_t psa = psa_crypto_init();
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attributes, PSA_ALG_HMAC(PSA_ALG_SHA_256));
    psa_key_id_t key = 0;
    size_t tag_len = 0;
    if (psa == PSA_SUCCESS) {
        psa = psa_import_key(&attributes, (const uint8_t *)token, 64, &key);
    }
    if (psa == PSA_SUCCESS) {
        psa = psa_mac_compute(key, PSA_ALG_HMAC(PSA_ALG_SHA_256),
                              signed_data, signed_len, tag, 32, &tag_len);
    }
    if (key != 0) {
        (void)psa_destroy_key(key);
    }
    psa_reset_key_attributes(&attributes);
    if (psa != PSA_SUCCESS || tag_len != 32) {
        heap_caps_free(dram_buf);
        *out_status = HOST_STATUS_ERROR;
        return ESP_FAIL;
    }
    volatile unsigned diff = 0;
    for (size_t i = 0; i < 32; i++) {
        diff |= (unsigned)(tag[i] ^ packet[32 + i]);
    }
    heap_caps_free(dram_buf);
    if (diff != 0) {
        *out_status = HOST_STATUS_AUTH;
        return ESP_ERR_INVALID_STATE;
    }

    cJSON *root = cJSON_ParseWithLength((const char *)packet + HOST_PACKET_HEADER_SIZE, payload_len);
    if (root == NULL) {
        *out_status = HOST_STATUS_BAD_REQUEST;
        return ESP_ERR_INVALID_ARG;
    }
    char session_id[HOST_SESSION_LEN];
    session_to_hex(packet + 8, session_id);
    err = apply_json(root, session_id, seq, packet[30], out_status);
    cJSON_Delete(root);
    return err;
}

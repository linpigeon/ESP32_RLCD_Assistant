/**
 * @file voice_engine.c
 * @brief 板端独立语音交互引擎：
 *        ES7210 双麦 16kHz → ESP-SR AFE (BSS/NSNet2/VADNet1)
 *        → MultiNet7 离线本地“牢大”唤醒（0 延迟播报内置 wake_man.wav，零云端误唤醒成本）
 *        → 直连 DeepSeek ASR (/v1/tools/asr)
 *        → 直连 DeepSeek Chat (/chat/completions，注入本机实时天气/室内/电费/日程上下文)
 *        → RLCD 屏幕实时展示 + 可选 OpenAI 兼容 HTTPS TTS 流式播报。
 *
 * 与上位机 EAV1 的关系：
 *   - 正常情况完全脱离上位机独立运行，上位机仅通过 /api/voice/config 修改配置；
 *   - 若上位机手动开启备用 EAV1 音频会话（host_audio_is_streaming() == true），
 *     本引擎自动暂停读取 I2S 让出麦克风/扬声器，会话结束后自动恢复。
 */

#include "voice_engine.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "app_state.h"
#include "bsp_audio.h"
#include "cJSON.h"
#include "esp_afe_config.h"
#include "esp_afe_sr_iface.h"
#include "esp_afe_sr_models.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_mn_iface.h"
#include "esp_mn_models.h"
#include "esp_mn_speech_commands.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host_audio.h"
#include "model_path.h"
#include "net_services.h"
#include "scheduler.h"
#include "utodo_client.h"
#include "voice_config.h"

/* 弱符号：避免 app_core 反向强依赖 ui，由 components/ui/ui.c 提供真实实现。 */
extern void ui_schedule_set_mode(int mode) __attribute__((weak));

#define VOICE_SAMPLE_RATE        16000
#define VOICE_MAX_UTTER_SAMPLES  (VOICE_SAMPLE_RATE * 10)   /* 最长单句 10s = 320 KB PSRAM */
#define VOICE_MIN_UTTER_SAMPLES  (VOICE_SAMPLE_RATE * 40 / 100) /* 最短 0.40s */
#define VOICE_WAKE_WINDOW_MS     15000
#define VOICE_FADE_SAMPLES       160                        /* 10 ms @ 16 kHz */
#define VOICE_HTTP_RESP_MAX      (32 * 1024)
#define VOICE_HISTORY_MAX_TURNS  6                          /* 保留最近 6 轮（12 条消息） */
#define VOICE_HISTORY_TEXT_MAX   320

#define VOICE_FEED_STACK_BYTES   8192
#define VOICE_FETCH_STACK_BYTES  16384
#define VOICE_NET_STACK_BYTES    16384
#define VOICE_TASK_PRIO          4

/* MultiNet7 离线命令词 ID */
#define MN_CMD_WAKE_DAFEIYU       1
#define MN_CMD_WAKE_NIHAO_DAFEIYU 2
#define MN_CMD_EXIT_ZAIJIAN       3
#define MN_CMD_EXIT_BAIBAI        4
#define MN_CMD_EXIT_TUIXIA        5

typedef enum {
    VOICE_JOB_WAKE_ONLY = 0,
    VOICE_JOB_UTTERANCE,
    VOICE_JOB_OFFLINE_EXIT,
    VOICE_JOB_TEST_WAKE,
    VOICE_JOB_SPEAK_TEXT,
} voice_job_kind_t;

typedef struct {
    voice_job_kind_t kind;
    int16_t         *pcm;           /* PSRAM 缓冲，由 voice_net 消费后释放 */
    size_t           samples;
    bool             offline_woken; /* 已由 MultiNet7 命中唤醒词（如“牢大，今天天气”） */
    char            *text;          /* VOICE_JOB_SPEAK_TEXT 使用，PSRAM 分配，消费后释放 */
} voice_job_t;

typedef struct {
    char user[VOICE_HISTORY_TEXT_MAX];
    char assistant[VOICE_HISTORY_TEXT_MAX];
} voice_turn_t;

static const char *TAG = "voice_eng";

/* 配置与运行态（互斥锁保护） */
static SemaphoreHandle_t s_mux;
static voice_config_t s_cfg;
static voice_runtime_status_t s_status;
static volatile bool s_started;
static volatile bool s_playing;
static volatile bool s_barge_in;
static volatile bool s_busy_net;
static int64_t s_awake_until_ms;

/* ESP-SR 句柄 */
static srmodel_list_t *s_models;
static const esp_afe_sr_iface_t *s_afe_iface;
static esp_afe_sr_data_t *s_afe_data;
static esp_mn_iface_t *s_multinet;
static model_iface_data_t *s_mn_data;
static bool s_sr_ready;

/* 队列与多轮对话历史（PSRAM） */
static QueueHandle_t s_job_queue;
static voice_turn_t *s_history;
static int s_history_count;

/* --------------------------------------------------------------------------
 * 工具函数
 * -------------------------------------------------------------------------- */
static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000LL;
}

static bool lock_state(int ms)
{
    return s_mux != NULL && xSemaphoreTake(s_mux, pdMS_TO_TICKS(ms)) == pdTRUE;
}

static void unlock_state(void)
{
    if (s_mux != NULL) {
        xSemaphoreGive(s_mux);
    }
}

static void get_cfg_copy(voice_config_t *out)
{
    if (lock_state(200)) {
        *out = s_cfg;
        unlock_state();
    } else {
        voice_config_defaults(out);
    }
}

static void set_voice_ui(const char *state, const char *message, bool active)
{
    if (lock_state(200)) {
        s_status.running = active;
        s_status.sr_ready = s_sr_ready;
        s_status.awake = (now_ms() <= s_awake_until_ms);
        (void)snprintf(s_status.state, sizeof(s_status.state), "%s", state ? state : "idle");
        (void)snprintf(s_status.message, sizeof(s_status.message), "%s", message ? message : "");
        unlock_state();
    }
    if (!host_audio_is_streaming()) {
        app_state_local_voice_update(active, state, message);
    }
}

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint16_t get_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool voice_barge_in_cb(void)
{
    if (!s_playing) {
        return false;
    }
    s_barge_in = true;
    s_awake_until_ms = now_ms() + VOICE_WAKE_WINDOW_MS;
    set_voice_ui("listening", "已打断播报，请直接说出指令", true);
    ESP_LOGI(TAG, "独立语音播报已通过 KEY 按键打断");
    return true;
}

static void play_wake_sound_sync(void)
{
    s_playing = true;
    s_barge_in = false;
    (void)host_audio_play_local_wake();
    s_playing = false;
}

static void play_exit_sound_sync(void)
{
    s_playing = true;
    s_barge_in = false;
    (void)host_audio_play_local_exit();
    s_playing = false;
}

static void handle_goodbye_reply(void)
{
    s_awake_until_ms = 0;
    set_voice_ui("speaking", "再见，有需要再叫我", true);
    play_exit_sound_sync();
    if (!s_barge_in) {
        vTaskDelay(pdMS_TO_TICKS(600));
        set_voice_ui("idle", "说“大肥鱼”语音唤醒", true);
    }
}

/* --------------------------------------------------------------------------
 * 文本清洗与唤醒词/退出词解析（与上位机 VoiceAssistantService 语义保持一致）
 * -------------------------------------------------------------------------- */
static bool is_ascii_punct_or_space(unsigned char c)
{
    return c <= 0x20 || c == ',' || c == '.' || c == '!' || c == '?' ||
           c == ':' || c == ';' || c == '"' || c == '\'' || c == '-';
}

static const char *skip_leading_punct_utf8(const char *s)
{
    static const char *const kPunct[] = {
        "，", "。", "、", "！", "？", "：", "；", "“", "”", "　", NULL
    };
    while (*s != '\0') {
        if (is_ascii_punct_or_space((unsigned char)*s)) {
            s++;
            continue;
        }
        bool matched = false;
        for (int i = 0; kPunct[i] != NULL; i++) {
            const size_t n = strlen(kPunct[i]);
            if (strncmp(s, kPunct[i], n) == 0) {
                s += n;
                matched = true;
                break;
            }
        }
        if (!matched) {
            break;
        }
    }
    return s;
}

static void trim_trailing_punct_utf8(char *s)
{
    static const char *const kPunct[] = {
        "，", "。", "、", "！", "？", "：", "；", "　", NULL
    };
    size_t len = strlen(s);
    while (len > 0) {
        if (is_ascii_punct_or_space((unsigned char)s[len - 1])) {
            s[--len] = '\0';
            continue;
        }
        bool matched = false;
        for (int i = 0; kPunct[i] != NULL; i++) {
            const size_t n = strlen(kPunct[i]);
            if (len >= n && memcmp(s + len - n, kPunct[i], n) == 0) {
                len -= n;
                s[len] = '\0';
                matched = true;
                break;
            }
        }
        if (!matched) {
            break;
        }
    }
}

static bool is_exit_phrase(const char *text)
{
    if (text == NULL) {
        return false;
    }
    char clean[64];
    (void)snprintf(clean, sizeof(clean), "%s", skip_leading_punct_utf8(text));
    trim_trailing_punct_utf8(clean);
    static const char *const kExits[] = {
        "再见", "拜拜", "拜", "退下", "退下吧", "结束对话", "退出对话",
        "退出", "不用了", "没事了", "休息吧", "好了谢谢", "谢谢再见",
        "先这样", "先这样吧", NULL
    };
    for (int i = 0; kExits[i] != NULL; i++) {
        if (strcmp(clean, kExits[i]) == 0) {
            return true;
        }
    }
    return false;
}

/** 若命中唤醒词返回 true，并将唤醒词之后的有效指令写入 out_cmd（纯唤醒时为空串）。 */
static bool extract_wake_command(const char *text, char *out_cmd, size_t out_cap)
{
    if (text == NULL || out_cmd == NULL || out_cap == 0) {
        return false;
    }
    out_cmd[0] = '\0';
    static const char *const kWakes[] = {
        "你好大肥鱼", "大肥鱼", "大肥余", "大飞鱼", "打肥鱼", "大非鱼", "大肥玉", "大肥语", NULL
    };
    for (int i = 0; kWakes[i] != NULL; i++) {
        const char *hit = strstr(text, kWakes[i]);
        if (hit != NULL) {
            const char *after = skip_leading_punct_utf8(hit + strlen(kWakes[i]));
            (void)snprintf(out_cmd, out_cap, "%s", after);
            trim_trailing_punct_utf8(out_cmd);
            return true;
        }
    }
    return false;
}

/** 清理 DeepSeek 回复里的 Markdown 符号与 [1] 引用角标，适合屏幕显示与口语播报。 */
static void sanitize_reply_text(char *s)
{
    if (s == NULL) {
        return;
    }
    char *r = s;
    char *w = s;
    bool prev_space = true;
    while (*r != '\0') {
        /* 去掉 [1] / [1,2] / [citation:1] */
        if (*r == '[') {
            const char *end = strchr(r + 1, ']');
            if (end != NULL && (size_t)(end - r) <= 16) {
                bool is_cite = true;
                for (const char *p = r + 1; p < end; p++) {
                    if (!(isdigit((unsigned char)*p) || *p == ',' || *p == '-' || *p == ' ' ||
                          strncasecmp(r + 1, "citation:", 9) == 0)) {
                        is_cite = false;
                        break;
                    }
                }
                if (is_cite) {
                    r = (char *)(end + 1);
                    continue;
                }
            }
        }
        /* 去掉 ** / __ / ` / # */
        if (*r == '*' || *r == '`' || *r == '#') {
            r++;
            continue;
        }
        if (*r == '\r' || *r == '\n' || *r == '\t' || *r == ' ') {
            if (!prev_space) {
                *w++ = ' ';
                prev_space = true;
            }
            r++;
            continue;
        }
        *w++ = *r++;
        prev_space = false;
    }
    while (w > s && *(w - 1) == ' ') {
        w--;
    }
    *w = '\0';
}

/* --------------------------------------------------------------------------
 * 音频预处理：去直流 + 目标 RMS/峰值自动增益归一化（与上位机一致）
 * -------------------------------------------------------------------------- */
static void preprocess_pcm_inplace(int16_t *pcm, size_t n)
{
    if (pcm == NULL || n == 0) {
        return;
    }
    double mean = 0.0;
    for (size_t i = 0; i < n; i++) {
        mean += (double)pcm[i];
    }
    mean /= (double)n;

    double sum_sq = 0.0;
    double peak = 0.0;
    float prev_in = 0.0f;
    float prev_out = 0.0f;
    for (size_t i = 0; i < n; i++) {
        const float x = (float)(((double)pcm[i] - mean) / 32768.0);
        const float y = 0.96953125f * (prev_out + x - prev_in);
        prev_in = x;
        prev_out = y;
        const double abs_y = fabs((double)y);
        if (abs_y > peak) {
            peak = abs_y;
        }
        sum_sq += (double)y * (double)y;
        /* 暂存回 pcm 之前先做限幅保护 */
        float clamped = y;
        if (clamped > 1.0f) clamped = 1.0f;
        if (clamped < -1.0f) clamped = -1.0f;
        pcm[i] = (int16_t)(clamped * 32767.0f);
    }

    const double rms = sqrt(sum_sq / (double)n);
    double gain = 1.0;
    if (peak > 1e-4 && rms > 1e-5) {
        const double g_peak = 0.78 / peak;
        const double g_rms = 0.12 / rms;
        gain = (g_peak < g_rms) ? g_peak : g_rms;
        if (peak > 0.95) {
            const double lim = 0.90 / peak;
            if (gain > lim) gain = lim;
        } else {
            if (gain < 1.0) gain = 1.0;
            if (gain > 10.0) gain = 10.0;
        }
    }
    if (gain > 1.05 || gain < 0.95) {
        for (size_t i = 0; i < n; i++) {
            double v = (double)pcm[i] * gain;
            if (v > 32767.0) v = 32767.0;
            if (v < -32768.0) v = -32768.0;
            pcm[i] = (int16_t)v;
        }
    }
}

/* --------------------------------------------------------------------------
 * HTTP 辅助：直连 DeepSeek ASR (multipart/form-data WAV)
 * -------------------------------------------------------------------------- */
static esp_err_t deepseek_asr_call(const voice_config_t *cfg, const char *api_key,
                                   int16_t *pcm, size_t samples,
                                   char *out_text, size_t out_cap)
{
    if (out_text == NULL || out_cap == 0 || pcm == NULL || samples == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    out_text[0] = '\0';
    preprocess_pcm_inplace(pcm, samples);

    static const char kBoundary[] = "----ESP32VoiceBoundary7MA4YWxk";
    char part_hdr[224];
    const int hdr_len = snprintf(
        part_hdr, sizeof(part_hdr),
        "--%s\r\n"
        "Content-Disposition: form-data; name=\"file\"; filename=\"speech.wav\"\r\n"
        "Content-Type: audio/wav\r\n\r\n",
        kBoundary);
    char part_tail[64];
    const int tail_len = snprintf(part_tail, sizeof(part_tail), "\r\n--%s--\r\n", kBoundary);
    if (hdr_len <= 0 || tail_len <= 0) {
        return ESP_FAIL;
    }

    const uint32_t data_bytes = (uint32_t)(samples * sizeof(int16_t));
    uint8_t wav_hdr[44];
    memcpy(wav_hdr, "RIFF", 4);
    put_le32(wav_hdr + 4, 36u + data_bytes);
    memcpy(wav_hdr + 8, "WAVEfmt ", 8);
    put_le32(wav_hdr + 16, 16u);
    put_le16(wav_hdr + 20, 1u);                        /* PCM */
    put_le16(wav_hdr + 22, 1u);                        /* Mono */
    put_le32(wav_hdr + 24, VOICE_SAMPLE_RATE);
    put_le32(wav_hdr + 28, VOICE_SAMPLE_RATE * 2u);
    put_le16(wav_hdr + 32, 2u);
    put_le16(wav_hdr + 34, 16u);
    memcpy(wav_hdr + 36, "data", 4);
    put_le32(wav_hdr + 40, data_bytes);

    const int total_len = hdr_len + 44 + (int)data_bytes + tail_len;

    esp_http_client_config_t hcfg = {
        .url = cfg->asr_endpoint,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 25000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = false,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
        .disable_auto_redirect = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&hcfg);
    if (client == NULL) {
        return ESP_ERR_NO_MEM;
    }

    char auth[VOICE_KEY_LEN + 16];
    char ctype[96];
    snprintf(auth, sizeof(auth), "Bearer %s", api_key);
    snprintf(ctype, sizeof(ctype), "multipart/form-data; boundary=%s", kBoundary);
    (void)esp_http_client_set_header(client, "Authorization", auth);
    (void)esp_http_client_set_header(client, "Content-Type", ctype);
    (void)esp_http_client_set_header(client, "Accept", "application/json");

    esp_err_t err = esp_http_client_open(client, total_len);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "DeepSeek ASR 连接失败: %s", esp_err_to_name(err));
        esp_http_client_cleanup(client);
        return err;
    }

    bool write_ok = (esp_http_client_write(client, part_hdr, hdr_len) == hdr_len) &&
                    (esp_http_client_write(client, (const char *)wav_hdr, 44) == 44);
    const uint8_t *p = (const uint8_t *)pcm;
    size_t left = data_bytes;
    while (write_ok && left > 0) {
        const size_t chunk = (left > 4096) ? 4096 : left;
        const int w = esp_http_client_write(client, (const char *)p, (int)chunk);
        if (w <= 0) {
            write_ok = false;
            break;
        }
        p += w;
        left -= (size_t)w;
    }
    if (write_ok) {
        write_ok = (esp_http_client_write(client, part_tail, tail_len) == tail_len);
    }
    if (!write_ok) {
        ESP_LOGW(TAG, "DeepSeek ASR 上传 WAV 失败");
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }

    const int64_t content_len = esp_http_client_fetch_headers(client);
    const int status = esp_http_client_get_status_code(client);
    char *resp = heap_caps_malloc(VOICE_HTTP_RESP_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (resp == NULL) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_ERR_NO_MEM;
    }
    size_t got = 0;
    while (got + 1 < VOICE_HTTP_RESP_MAX) {
        const int r = esp_http_client_read(client, resp + got, (int)(VOICE_HTTP_RESP_MAX - 1 - got));
        if (r <= 0) {
            break;
        }
        got += (size_t)r;
    }
    resp[got] = '\0';
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    (void)content_len;

    if (status < 200 || status >= 300) {
        ESP_LOGW(TAG, "DeepSeek ASR HTTP %d: %.160s", status, resp);
        heap_caps_free(resp);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_ParseWithLength(resp, got);
    heap_caps_free(resp);
    if (root == NULL) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    const cJSON *txt = cJSON_GetObjectItemCaseSensitive(root, "text");
    if (cJSON_IsString(txt) && txt->valuestring != NULL) {
        const char *trimmed = skip_leading_punct_utf8(txt->valuestring);
        (void)snprintf(out_text, out_cap, "%s", trimmed);
        trim_trailing_punct_utf8(out_text);
    }
    cJSON_Delete(root);
    return ESP_OK;
}

/* --------------------------------------------------------------------------
 * 构造板端实时上下文 + 语音动作解析，并直连 DeepSeek Chat (/chat/completions)
 *   - System Prompt 保持严格静态（字节不变），确保 DeepSeek Prefix Cache 命中率 >=96%；
 *   - 实时板端状态（时间/天气/预警/日程/云端待办 #1..#12）仅拼接在当轮 user 消息前，
 *     不写入多轮对话历史，兼顾实时性与低 token 开销。
 * -------------------------------------------------------------------------- */
static const char kVoiceSystemPrompt[] =
    "你是 ESP32 桌面助手“大肥鱼”的板载语音模块，已联网且每轮都会收到【板端实况】。"
    "请用简洁自然的中文口语回答，不超过三句话，不要使用 Markdown、列表符号或引用角标。\n"
    "当用户明确要求执行以下板端操作时，先正常口语回复确认，再在回复末尾追加一行且仅一行指令标记：\n"
    "1. 新建云端待办：[[ACTION:{\"op\":\"utodo_add\",\"title\":\"事项标题\",\"due\":\"YYYY-MM-DD HH:MM\",\"priority\":\"normal\",\"note\":\"\"}]]\n"
    "   due 必须根据【板端实况】当前时间推算为东八区时间，无截止时间留空字符串 \"\"；priority 可选 low/normal/high/urgent。\n"
    "2. 勾选完成待办：[[ACTION:{\"op\":\"utodo_done\",\"index\":1,\"title\":\"对应标题\"}]]\n"
    "   index 填【云端待办】中的序号（从1开始），未匹配序号时填 0 并填 title。\n"
    "3. 切换右栏视图：[[ACTION:{\"op\":\"view_mode\",\"mode\":\"todo\"}]]\n"
    "   mode 可选 \"agenda\"（今日日程）、\"todo\"（云端待办）、\"month\"（整月日历）。\n"
    "普通问答或查询切勿输出 [[ACTION:...]]。";

static void format_due_brief(int64_t due_ms, char *out, size_t cap)
{
    if (due_ms <= 0) {
        (void)snprintf(out, cap, "无截止");
        return;
    }
    const time_t sec = (time_t)(due_ms / 1000LL);
    struct tm dtm;
    memset(&dtm, 0, sizeof(dtm));
    localtime_r(&sec, &dtm);
    (void)snprintf(out, cap, "%02u-%02u %02u:%02u",
                   (unsigned)(dtm.tm_mon + 1) % 100u,
                   (unsigned)dtm.tm_mday % 100u,
                   (unsigned)dtm.tm_hour % 100u,
                   (unsigned)dtm.tm_min % 100u);
}

static int64_t parse_due_local_ms(const char *s)
{
    if (s == NULL || s[0] == '\0') {
        return 0;
    }
    int y = 0, mo = 0, d = 0, h = 23, mi = 59;
    const int n = sscanf(s, "%d-%d-%d %d:%d", &y, &mo, &d, &h, &mi);
    if (n < 3) {
        if (sscanf(s, "%d-%d-%dT%d:%d", &y, &mo, &d, &h, &mi) < 3) {
            return 0;
        }
    }
    if (y < 2020 || y > 2100 || mo < 1 || mo > 12 || d < 1 || d > 31) {
        return 0;
    }
    if (h < 0 || h > 23) h = 23;
    if (mi < 0 || mi > 59) mi = 59;
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = h;
    t.tm_min = mi;
    t.tm_sec = 0;
    t.tm_isdst = -1;
    const time_t epoch = mktime(&t);
    if (epoch <= 0) {
        return 0;
    }
    return (int64_t)epoch * 1000LL;
}

static void build_live_context(char *buf, size_t cap, utodo_snapshot_t *out_todo)
{
    app_snapshot_t *snap = heap_caps_malloc(sizeof(app_snapshot_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    sched_day_t *day_buf = heap_caps_malloc(sizeof(sched_day_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (snap == NULL || day_buf == NULL) {
        heap_caps_free(snap);
        heap_caps_free(day_buf);
        (void)snprintf(buf, cap, "【板端实况】内存紧张，暂缺实况\n");
        return;
    }
    app_state_snapshot(snap);

    int pos = 0;
    pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0, "【板端实况】\n");
    if (snap->wall_time > 1700000000LL) {
        static const char *const kWday[7] = {
            "星期日", "星期一", "星期二", "星期三", "星期四", "星期五", "星期六"
        };
        const int wd = (snap->local.tm_wday >= 0 && snap->local.tm_wday < 7) ? snap->local.tm_wday : 0;
        pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0,
                        "当前时间：%04d-%02d-%02d %02d:%02d（%s）\n",
                        snap->local.tm_year + 1900, snap->local.tm_mon + 1, snap->local.tm_mday,
                        snap->local.tm_hour, snap->local.tm_min, kWday[wd]);
    }
    if (snap->weather.city[0] != '\0') {
        pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0,
                        "城市：%s", snap->weather.city);
        if (snap->weather.now.valid) {
            pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0,
                            "，当前天气 %s %d℃，湿度 %d%%",
                            snap->weather.now.text, (int)snap->weather.now.temp, (int)snap->weather.now.humidity);
        }
        if (snap->weather.day_count > 0) {
            pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0,
                            "，今日 %d~%d℃ %s",
                            (int)snap->weather.days[0].temp_min, (int)snap->weather.days[0].temp_max,
                            snap->weather.days[0].text_day);
        }
        if (snap->weather.alert_count > 0) {
            const weather_alert_t *al = &snap->weather.alerts[0];
            pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0,
                            "，生效预警：%s",
                            al->title[0] ? al->title : al->type);
        }
        pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0, "\n");
    }
    if (snap->indoor.valid) {
        pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0,
                        "室内温湿度：%.1f℃，%.0f%%\n",
                        (double)snap->indoor.temp_c, (double)snap->indoor.humidity);
    }
    if (snap->elec.valid) {
        pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0,
                        "宿舍电费余额：%.2f 度（%s）\n",
                        (double)snap->elec.balance, snap->elec.low ? "余额偏低预警" : "正常");
    }
    if (snap->power.valid) {
        pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0,
                        "设备电量：%u%%（%s）\n",
                        (unsigned)snap->power.percent,
                        snap->power.source == APP_SRC_USB ? "USB 供电" : "电池供电");
    }
    if (scheduler_get_today(day_buf) == ESP_OK && day_buf->count > 0) {
        pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0, "今日日程：");
        for (uint8_t i = 0; i < day_buf->count && i < 5; i++) {
            pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0,
                            "%s%s%s %s%s；",
                            day_buf->items[i].all_day ? "全天" : day_buf->items[i].start,
                            day_buf->items[i].end[0] ? "-" : "",
                            day_buf->items[i].end,
                            day_buf->items[i].title,
                            day_buf->items[i].location[0] ? day_buf->items[i].location : "");
        }
        pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0, "\n");
    }
    if (scheduler_get_tomorrow(day_buf) == ESP_OK && day_buf->count > 0) {
        pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0, "明日日程：");
        for (uint8_t i = 0; i < day_buf->count && i < 4; i++) {
            pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0,
                            "%s %s；",
                            day_buf->items[i].all_day ? "全天" : day_buf->items[i].start,
                            day_buf->items[i].title);
        }
        pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0, "\n");
    }

    if (out_todo != NULL) {
        utodo_client_get_snapshot(out_todo);
        if (out_todo->configured) {
            if (out_todo->valid) {
                pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0,
                                "【云端待办】共 %u 项（逾期 %u，今日 %u，3日内 %u）：\n",
                                (unsigned)out_todo->total_pending, (unsigned)out_todo->overdue_count,
                                (unsigned)out_todo->due_today_count, (unsigned)out_todo->due_3d_count);
                for (uint8_t i = 0; i < out_todo->count && i < UTODO_MAX_ITEMS; i++) {
                    const utodo_item_t *it = &out_todo->items[i];
                    char due_s[20];
                    format_due_brief(it->due_at_ms, due_s, sizeof(due_s));
                    pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0,
                                    "#%u %s（%s%s%s%s）\n",
                                    (unsigned)(i + 1), it->title,
                                    it->overdue ? "已逾期 " : "", due_s,
                                    it->meta[0] ? "，" : "", it->meta);
                }
            } else {
                pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0,
                                "【云端待办】已配置但暂未同步成功（%s）\n",
                                out_todo->last_err[0] ? out_todo->last_err : "同步中");
            }
        }
    }

    utodo_notif_t *nhist = heap_caps_malloc(UTODO_NOTIF_HISTORY_MAX * sizeof(utodo_notif_t),
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (nhist != NULL) {
        const size_t ncnt = utodo_client_get_history(nhist, UTODO_NOTIF_HISTORY_MAX);
        if (ncnt > 0) {
            pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0, "【近期云推送】\n");
            for (size_t i = 0; i < ncnt; i++) {
                char ts_str[12] = "--:--";
                if (nhist[i].received_at > 1700000000LL) {
                    const time_t tsec = (time_t)nhist[i].received_at;
                    struct tm ltm;
                    memset(&ltm, 0, sizeof(ltm));
                    localtime_r(&tsec, &ltm);
                    snprintf(ts_str, sizeof(ts_str), "%02u:%02u",
                             (unsigned)ltm.tm_hour % 100u, (unsigned)ltm.tm_min % 100u);
                }
                pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0,
                                "%u. [%s] %s%s%s\n",
                                (unsigned)(i + 1), ts_str, nhist[i].title,
                                nhist[i].body[0] ? "：" : "", nhist[i].body);
            }
        }
        heap_caps_free(nhist);
    }

    const int64_t host_age = now_ms() - snap->host.received_ms;
    if (snap->host.valid && host_age >= 0 && host_age <= HOST_STALE_MS && snap->host.cpu_valid) {
        pos += snprintf(buf + pos, (pos < (int)cap) ? cap - (size_t)pos : 0,
                        "电脑状态（%s）：CPU %.0f%%，内存 %.0f%%\n",
                        snap->host.hostname[0] ? snap->host.hostname : "PC",
                        (double)snap->host.cpu_percent, (double)snap->host.memory_percent);
    }

    heap_caps_free(snap);
    heap_caps_free(day_buf);
}

/** 提取并执行 DeepSeek 回复末尾的 [[ACTION:{...}]] 指令，并从口语文本中剥离标记。 */
static void execute_reply_action(char *reply, size_t cap, const utodo_snapshot_t *todo_snap)
{
    if (reply == NULL) {
        return;
    }
    char *tag = strstr(reply, "[[ACTION:");
    if (tag == NULL) {
        return;
    }
    char *json_start = tag + 9;
    char *tag_end = strstr(json_start, "]]");
    const size_t json_len = (tag_end != NULL) ? (size_t)(tag_end - json_start) : strlen(json_start);

    cJSON *act = (json_len > 2 && json_len < 512)
                     ? cJSON_ParseWithLength(json_start, json_len)
                     : NULL;

    /* 从口语文本中剥离 [[ACTION:...]] */
    if (tag_end != NULL) {
        memmove(tag, tag_end + 2, strlen(tag_end + 2) + 1);
    } else {
        *tag = '\0';
    }
    size_t rlen = strlen(reply);
    while (rlen > 0 && (reply[rlen - 1] == ' ' || reply[rlen - 1] == '\n' || reply[rlen - 1] == '\r')) {
        reply[--rlen] = '\0';
    }

    if (act == NULL) {
        ESP_LOGW(TAG, "语音动作 JSON 解析失败");
        return;
    }

    const cJSON *jop = cJSON_GetObjectItemCaseSensitive(act, "op");
    const char *op = cJSON_IsString(jop) ? jop->valuestring : "";
    char note_append[128] = { 0 };

    if (strcmp(op, "utodo_add") == 0) {
        const cJSON *jt = cJSON_GetObjectItemCaseSensitive(act, "title");
        const cJSON *jd = cJSON_GetObjectItemCaseSensitive(act, "due");
        const cJSON *jp = cJSON_GetObjectItemCaseSensitive(act, "priority");
        const cJSON *jn = cJSON_GetObjectItemCaseSensitive(act, "note");
        const char *title = cJSON_IsString(jt) ? jt->valuestring : "";
        const char *due_str = cJSON_IsString(jd) ? jd->valuestring : "";
        const char *prio = cJSON_IsString(jp) ? jp->valuestring : "normal";
        const char *note = cJSON_IsString(jn) ? jn->valuestring : "";
        if (title[0] != '\0') {
            const int64_t due_ms = parse_due_local_ms(due_str);
            char err_msg[64] = { 0 };
            ESP_LOGI(TAG, "语音动作 utodo_add: title=\"%s\" due=\"%s\"(%lld) prio=%s",
                     title, due_str, (long long)due_ms, prio);
            if (utodo_client_create_todo(title, due_ms, prio, note, err_msg, sizeof(err_msg)) == ESP_OK) {
                if (ui_schedule_set_mode != NULL) {
                    ui_schedule_set_mode(1); /* 自动切到「云端待办」立即确认 */
                }
            } else {
                snprintf(note_append, sizeof(note_append), "不过写入云端失败，%s。",
                         err_msg[0] ? err_msg : "请检查云同步配置");
            }
        }
    } else if (strcmp(op, "utodo_done") == 0) {
        const cJSON *ji = cJSON_GetObjectItemCaseSensitive(act, "index");
        const cJSON *jt = cJSON_GetObjectItemCaseSensitive(act, "title");
        const int idx = cJSON_IsNumber(ji) ? ji->valueint : 0;
        const char *title = cJSON_IsString(jt) ? jt->valuestring : "";
        const char *target_id = NULL;
        if (todo_snap != NULL && idx >= 1 && idx <= (int)todo_snap->count) {
            target_id = todo_snap->items[idx - 1].id;
        } else if (todo_snap != NULL && title[0] != '\0') {
            for (uint8_t i = 0; i < todo_snap->count; i++) {
                if (strstr(todo_snap->items[i].title, title) != NULL ||
                    strstr(title, todo_snap->items[i].title) != NULL) {
                    target_id = todo_snap->items[i].id;
                    break;
                }
            }
        }
        if (target_id != NULL && target_id[0] != '\0') {
            char err_msg[64] = { 0 };
            ESP_LOGI(TAG, "语音动作 utodo_done: idx=%d id=%s", idx, target_id);
            if (utodo_client_mark_done(target_id, true, err_msg, sizeof(err_msg)) == ESP_OK) {
                if (ui_schedule_set_mode != NULL) {
                    ui_schedule_set_mode(1);
                }
            } else {
                snprintf(note_append, sizeof(note_append), "不过标记完成失败，%s。",
                         err_msg[0] ? err_msg : "请稍后再试");
            }
        } else {
            (void)strlcpy(note_append, "不过没有在当前待办列表里找到对应事项。", sizeof(note_append));
        }
    } else if (strcmp(op, "view_mode") == 0) {
        const cJSON *jm = cJSON_GetObjectItemCaseSensitive(act, "mode");
        const char *mstr = cJSON_IsString(jm) ? jm->valuestring : "";
        int mode = -1;
        if (strcmp(mstr, "agenda") == 0) mode = 0;
        else if (strcmp(mstr, "todo") == 0) mode = 1;
        else if (strcmp(mstr, "month") == 0) mode = 2;
        if (mode >= 0 && ui_schedule_set_mode != NULL) {
            ESP_LOGI(TAG, "语音动作 view_mode: %s (%d)", mstr, mode);
            ui_schedule_set_mode(mode);
        }
    }

    cJSON_Delete(act);

    if (note_append[0] != '\0') {
        const size_t cur = strlen(reply);
        if (cur + 2 < cap) {
            snprintf(reply + cur, cap - cur, "%s%s", cur > 0 ? " " : "", note_append);
        }
    }
}

static esp_err_t deepseek_chat_once(const voice_config_t *cfg, const char *api_key,
                                    const char *user_text, bool use_tools, bool use_thinking,
                                    int *out_http_status, char *out_reply, size_t out_cap)
{
    *out_http_status = 0;
    out_reply[0] = '\0';

    char *live_ctx = heap_caps_malloc(3584, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    utodo_snapshot_t *todo_snap = heap_caps_malloc(sizeof(utodo_snapshot_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (live_ctx == NULL || todo_snap == NULL) {
        heap_caps_free(live_ctx);
        heap_caps_free(todo_snap);
        return ESP_ERR_NO_MEM;
    }
    build_live_context(live_ctx, 3072, todo_snap);
    const size_t ctx_len = strlen(live_ctx);
    snprintf(live_ctx + ctx_len, 3584 - ctx_len, "\n用户说：%s", user_text);

    cJSON *req = cJSON_CreateObject();
    cJSON *msgs = cJSON_AddArrayToObject(req, "messages");
    cJSON_AddStringToObject(req, "model", cfg->chat_model);
    cJSON_AddBoolToObject(req, "stream", false);

    cJSON *sys_m = cJSON_CreateObject();
    cJSON_AddStringToObject(sys_m, "role", "system");
    cJSON_AddStringToObject(sys_m, "content", kVoiceSystemPrompt);
    cJSON_AddItemToArray(msgs, sys_m);

    if (s_history != NULL && lock_state(200)) {
        for (int i = 0; i < s_history_count; i++) {
            cJSON *um = cJSON_CreateObject();
            cJSON_AddStringToObject(um, "role", "user");
            cJSON_AddStringToObject(um, "content", s_history[i].user);
            cJSON_AddItemToArray(msgs, um);

            cJSON *am = cJSON_CreateObject();
            cJSON_AddStringToObject(am, "role", "assistant");
            cJSON_AddStringToObject(am, "content", s_history[i].assistant);
            cJSON_AddItemToArray(msgs, am);
        }
        unlock_state();
    }

    cJSON *cur_m = cJSON_CreateObject();
    cJSON_AddStringToObject(cur_m, "role", "user");
    cJSON_AddStringToObject(cur_m, "content", live_ctx);
    cJSON_AddItemToArray(msgs, cur_m);
    heap_caps_free(live_ctx);

    if (use_tools) {
        cJSON *tools = cJSON_AddArrayToObject(req, "tools");
        cJSON *t1 = cJSON_CreateObject();
        cJSON_AddStringToObject(t1, "type", "deepseek_web_search");
        cJSON_AddItemToArray(tools, t1);
        cJSON *t2 = cJSON_CreateObject();
        cJSON_AddStringToObject(t2, "type", "deepseek_read_url");
        cJSON_AddItemToArray(tools, t2);
    }
    if (use_tools || use_thinking) {
        cJSON *th = cJSON_AddObjectToObject(req, "thinking");
        cJSON_AddStringToObject(th, "type", use_thinking ? "enabled" : "disabled");
    }

    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (body == NULL) {
        heap_caps_free(todo_snap);
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_config_t hcfg = {
        .url = cfg->chat_endpoint,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 45000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = false,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
        .disable_auto_redirect = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&hcfg);
    if (client == NULL) {
        free(body);
        heap_caps_free(todo_snap);
        return ESP_ERR_NO_MEM;
    }
    char auth[VOICE_KEY_LEN + 16];
    snprintf(auth, sizeof(auth), "Bearer %s", api_key);
    (void)esp_http_client_set_header(client, "Authorization", auth);
    (void)esp_http_client_set_header(client, "Content-Type", "application/json");
    (void)esp_http_client_set_header(client, "Accept", "application/json");

    const size_t body_len = strlen(body);
    esp_err_t err = esp_http_client_open(client, (int)body_len);
    if (err != ESP_OK) {
        free(body);
        heap_caps_free(todo_snap);
        esp_http_client_cleanup(client);
        return err;
    }
    const int written = esp_http_client_write(client, body, (int)body_len);
    free(body);
    if (written != (int)body_len) {
        heap_caps_free(todo_snap);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_FAIL;
    }

    (void)esp_http_client_fetch_headers(client);
    const int status = esp_http_client_get_status_code(client);
    *out_http_status = status;

    char *resp = heap_caps_malloc(VOICE_HTTP_RESP_MAX, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (resp == NULL) {
        heap_caps_free(todo_snap);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return ESP_ERR_NO_MEM;
    }
    size_t got = 0;
    while (got + 1 < VOICE_HTTP_RESP_MAX) {
        const int r = esp_http_client_read(client, resp + got, (int)(VOICE_HTTP_RESP_MAX - 1 - got));
        if (r <= 0) {
            break;
        }
        got += (size_t)r;
    }
    resp[got] = '\0';
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (status < 200 || status >= 300) {
        ESP_LOGW(TAG, "DeepSeek Chat HTTP %d: %.160s", status, resp);
        heap_caps_free(resp);
        heap_caps_free(todo_snap);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_ParseWithLength(resp, got);
    heap_caps_free(resp);
    if (root == NULL) {
        heap_caps_free(todo_snap);
        return ESP_ERR_INVALID_RESPONSE;
    }
    const cJSON *choices = cJSON_GetObjectItemCaseSensitive(root, "choices");
    const cJSON *first = cJSON_IsArray(choices) ? cJSON_GetArrayItem(choices, 0) : NULL;
    const cJSON *msg = first ? cJSON_GetObjectItemCaseSensitive(first, "message") : NULL;
    const cJSON *content = msg ? cJSON_GetObjectItemCaseSensitive(msg, "content") : NULL;
    if (cJSON_IsString(content) && content->valuestring != NULL) {
        (void)snprintf(out_reply, out_cap, "%s", content->valuestring);
        execute_reply_action(out_reply, out_cap, todo_snap);
        sanitize_reply_text(out_reply);
    }
    cJSON_Delete(root);
    heap_caps_free(todo_snap);
    return out_reply[0] != '\0' ? ESP_OK : ESP_ERR_INVALID_RESPONSE;
}

static esp_err_t deepseek_chat_call(const voice_config_t *cfg, const char *api_key,
                                    const char *user_text, char *out_reply, size_t out_cap)
{
    int status = 0;
    esp_err_t err = deepseek_chat_once(cfg, api_key, user_text, cfg->web_search, cfg->thinking,
                                       &status, out_reply, out_cap);
    if (err != ESP_OK && status == 400 && (cfg->web_search || cfg->thinking)) {
        ESP_LOGW(TAG, "DeepSeek Chat 不支持 tools/thinking，自动降级为纯对话");
        err = deepseek_chat_once(cfg, api_key, user_text, false, false, &status, out_reply, out_cap);
    }
    if (err == ESP_OK && s_history != NULL && lock_state(200)) {
        if (s_history_count >= VOICE_HISTORY_MAX_TURNS) {
            memmove(&s_history[0], &s_history[1],
                    (size_t)(VOICE_HISTORY_MAX_TURNS - 1) * sizeof(voice_turn_t));
            s_history_count = VOICE_HISTORY_MAX_TURNS - 1;
        }
        (void)snprintf(s_history[s_history_count].user, sizeof(s_history[0].user), "%s", user_text);
        (void)snprintf(s_history[s_history_count].assistant, sizeof(s_history[0].assistant), "%s", out_reply);
        s_history_count++;
        unlock_state();
    }
    return err;
}

/* --------------------------------------------------------------------------
 * HTTPS 流式 TTS 播报（PSRAM 512KB 环形缓冲 + Core 1 高优先级稳态 I2S 播放）：
 *   - Core 0 专注 HTTPS 拉流 + 3-tap 抗混叠降采样（24kHz → 16kHz）+ -3 dB 削峰余量；
 *   - Core 1（播报期间 AFE 暂停，核心完全空闲）以高优先级稳态喂 I2S DMA，
 *     预缓冲 600 ms 吸收 Wi-Fi/TLS 抖动，启停/欠载/打断全程 16 ms 平滑淡入淡出彻底消爆音；
 *   - 原生支持 DeepSeek 官方 TTS (/v1/tools/tts，format=pcm) 及 OpenAI /v1/audio/speech (wav)。
 * -------------------------------------------------------------------------- */
#define TTS_RING_SAMPLES    262144U          /* 512 KB PSRAM = 16.38s @ 16 kHz 单声道 */
#define TTS_RING_MASK       (TTS_RING_SAMPLES - 1U)
#define TTS_PREBUF_SAMPLES  9600U            /* 起播前预缓冲 600 ms，吸收网络抖动 */
#define TTS_REBUF_SAMPLES   4800U            /* 极端网络卡顿欠载后的重缓冲 300 ms */
#define TTS_PLAY_CHUNK      320U             /* 20 ms 稳态写片 */
#define TTS_FADE_LEN        256              /* 16 ms 淡入/淡出平滑窗 */
#define TTS_GAIN_HEADROOM   0.72f            /* -2.85 dB 余量，防 1W 小喇叭满幅破音 */

typedef struct {
    int16_t          *ring;
    portMUX_TYPE      lock;
    size_t            wr_idx;
    size_t            rd_idx;
    bool              eof;
    bool              abort_req;
    size_t            underruns;
    size_t            played_samples;
    SemaphoreHandle_t done_sem;
} tts_stream_t;

static size_t tts_ring_avail(tts_stream_t *s)
{
    portENTER_CRITICAL(&s->lock);
    const size_t avail = s->wr_idx - s->rd_idx;
    portEXIT_CRITICAL(&s->lock);
    return avail;
}

static size_t tts_ring_push(tts_stream_t *s, const int16_t *src, size_t n)
{
    portENTER_CRITICAL(&s->lock);
    const size_t used = s->wr_idx - s->rd_idx;
    const size_t free_n = (used < TTS_RING_SAMPLES) ? (TTS_RING_SAMPLES - used) : 0;
    const size_t take = (n < free_n) ? n : free_n;
    const size_t pos = s->wr_idx & TTS_RING_MASK;
    const size_t first = ((TTS_RING_SAMPLES - pos) < take) ? (TTS_RING_SAMPLES - pos) : take;
    if (first > 0) {
        memcpy(s->ring + pos, src, first * sizeof(int16_t));
    }
    if (take > first) {
        memcpy(s->ring, src + first, (take - first) * sizeof(int16_t));
    }
    s->wr_idx += take;
    portEXIT_CRITICAL(&s->lock);
    return take;
}

static size_t tts_ring_pop(tts_stream_t *s, int16_t *dst, size_t n, bool *out_eof)
{
    portENTER_CRITICAL(&s->lock);
    const size_t avail = s->wr_idx - s->rd_idx;
    const size_t take = (n < avail) ? n : avail;
    const size_t pos = s->rd_idx & TTS_RING_MASK;
    const size_t first = ((TTS_RING_SAMPLES - pos) < take) ? (TTS_RING_SAMPLES - pos) : take;
    if (first > 0) {
        memcpy(dst, s->ring + pos, first * sizeof(int16_t));
    }
    if (take > first) {
        memcpy(dst + first, s->ring, (take - first) * sizeof(int16_t));
    }
    s->rd_idx += take;
    if (out_eof != NULL) {
        *out_eof = s->eof;
    }
    portEXIT_CRITICAL(&s->lock);
    return take;
}

static void tts_player_task(void *arg)
{
    tts_stream_t *s = (tts_stream_t *)arg;
    int16_t *mono = heap_caps_malloc(TTS_PLAY_CHUNK * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *stereo = heap_caps_malloc(TTS_PLAY_CHUNK * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (mono == NULL || stereo == NULL) {
        heap_caps_free(mono);
        heap_caps_free(stereo);
        xSemaphoreGive(s->done_sem);
        vTaskDelete(NULL);
        return;
    }

    /* 等待预缓冲达标（600 ms）或短句已收完 EOF */
    for (;;) {
        portENTER_CRITICAL(&s->lock);
        const size_t avail = s->wr_idx - s->rd_idx;
        const bool done = s->eof;
        const bool abort_now = s->abort_req || s_barge_in || host_audio_is_streaming();
        portEXIT_CRITICAL(&s->lock);
        if (abort_now || done || avail >= TTS_PREBUF_SAMPLES) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(15));
    }

    if (tts_ring_avail(s) == 0 || s_barge_in || host_audio_is_streaming()) {
        heap_caps_free(mono);
        heap_caps_free(stereo);
        xSemaphoreGive(s->done_sem);
        vTaskDelete(NULL);
        return;
    }

    /* 先写 20 ms 静音稳住 DAC 零点后再开功放，彻底消除开机“啪”声 */
    memset(stereo, 0, TTS_PLAY_CHUNK * 2 * sizeof(int16_t));
    (void)bsp_audio_write(stereo, (int)(TTS_PLAY_CHUNK * 2));
    bsp_audio_set_playing(true);

    float env = 0.0f;
    const float env_step = 1.0f / (float)TTS_FADE_LEN;
    bool paused_rebuf = false;

    for (;;) {
        portENTER_CRITICAL(&s->lock);
        const bool abort_now = s->abort_req || s_barge_in || host_audio_is_streaming();
        const bool eof_now = s->eof;
        const size_t avail_now = s->wr_idx - s->rd_idx;
        portEXIT_CRITICAL(&s->lock);

        if (abort_now) {
            /* 打断时在 16 ms 内平滑归零，绝不硬切断 */
            if (env > 0.001f && avail_now > 0) {
                bool dummy = false;
                const size_t n = tts_ring_pop(s, mono, TTS_PLAY_CHUNK, &dummy);
                for (size_t i = 0; i < n; i++) {
                    env -= env_step;
                    if (env < 0.0f) env = 0.0f;
                    const int16_t v = (int16_t)((float)mono[i] * env);
                    stereo[i * 2] = v;
                    stereo[i * 2 + 1] = v;
                }
                if (n > 0) {
                    (void)bsp_audio_write(stereo, (int)(n * 2));
                }
            }
            break;
        }

        if (paused_rebuf) {
            if (!eof_now && avail_now < TTS_REBUF_SAMPLES) {
                memset(stereo, 0, TTS_PLAY_CHUNK * 2 * sizeof(int16_t));
                (void)bsp_audio_write(stereo, (int)(TTS_PLAY_CHUNK * 2));
                continue;
            }
            paused_rebuf = false;
        }

        if (avail_now == 0) {
            if (eof_now) {
                break;
            }
            s->underruns++;
            paused_rebuf = true;
            memset(stereo, 0, TTS_PLAY_CHUNK * 2 * sizeof(int16_t));
            (void)bsp_audio_write(stereo, (int)(TTS_PLAY_CHUNK * 2));
            continue;
        }

        bool is_eof = false;
        const size_t n = tts_ring_pop(s, mono, TTS_PLAY_CHUNK, &is_eof);
        const size_t rem_after = tts_ring_avail(s);
        const bool will_underrun = (!is_eof && rem_after < TTS_PLAY_CHUNK);
        const bool is_tail = (is_eof && rem_after == 0);

        for (size_t i = 0; i < n; i++) {
            if (will_underrun || (is_tail && (n - i) <= (size_t)TTS_FADE_LEN)) {
                env -= env_step;
                if (env < 0.0f) env = 0.0f;
            } else if (env < 1.0f) {
                env += env_step;
                if (env > 1.0f) env = 1.0f;
            }
            const int16_t v = (int16_t)((float)mono[i] * env);
            stereo[i * 2] = v;
            stereo[i * 2 + 1] = v;
        }
        if (n > 0) {
            (void)bsp_audio_write(stereo, (int)(n * 2));
            s->played_samples += n;
        }
        if (will_underrun) {
            s->underruns++;
            paused_rebuf = true;
        }
        if (is_tail) {
            break;
        }
    }

    /* 写 40 ms 静音冲刷全部 I2S DMA 缓冲后再关闭功放，随后冷却 150 ms 防回声误触 VAD */
    memset(stereo, 0, TTS_PLAY_CHUNK * 2 * sizeof(int16_t));
    (void)bsp_audio_write(stereo, (int)(TTS_PLAY_CHUNK * 2));
    (void)bsp_audio_write(stereo, (int)(TTS_PLAY_CHUNK * 2));
    bsp_audio_set_playing(false);
    vTaskDelay(pdMS_TO_TICKS(150));

    heap_caps_free(mono);
    heap_caps_free(stereo);
    xSemaphoreGive(s->done_sem);
    vTaskDelete(NULL);
}

static void play_optional_http_tts(const voice_config_t *cfg, const char *fallback_api_key, const char *text)
{
    if (cfg->tts_endpoint[0] == '\0' || text == NULL || text[0] == '\0') {
        return;
    }

    const bool is_deepseek_tts = (strstr(cfg->tts_endpoint, "/v1/tools/tts") != NULL);
    cJSON *req = cJSON_CreateObject();
    if (req == NULL) {
        return;
    }
    if (is_deepseek_tts) {
        const char *vid = "stella";
        if (strcmp(cfg->tts_voice, "tide") == 0 || strcmp(cfg->tts_voice, "stella") == 0) {
            vid = cfg->tts_voice;
        }
        cJSON_AddStringToObject(req, "text", text);
        cJSON_AddStringToObject(req, "voice_id", vid);
        cJSON_AddStringToObject(req, "format", "pcm");
        cJSON_AddBoolToObject(req, "filter_markdown", true);
    } else {
        cJSON_AddStringToObject(req, "model", cfg->tts_model[0] ? cfg->tts_model : "tts-1");
        cJSON_AddStringToObject(req, "voice", cfg->tts_voice[0] ? cfg->tts_voice : "alloy");
        cJSON_AddStringToObject(req, "input", text);
        cJSON_AddStringToObject(req, "response_format", "wav");
    }
    char *body = cJSON_PrintUnformatted(req);
    cJSON_Delete(req);
    if (body == NULL) {
        return;
    }

    /* 播报拉流期间暂时关闭 Wi-Fi Modem Sleep，彻底消除 DTIM 唤醒引起的 100~300ms 抖动 */
    net_host_activity(20000);

    esp_http_client_config_t hcfg = {
        .url = cfg->tts_endpoint,
        .method = HTTP_METHOD_POST,
        .timeout_ms = 30000,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = false,
        .buffer_size = 4096,
        .buffer_size_tx = 2048,
        .disable_auto_redirect = true,
    };
    esp_http_client_handle_t client = esp_http_client_init(&hcfg);
    if (client == NULL) {
        free(body);
        return;
    }
    const char *use_key = (cfg->tts_key[0] != '\0')
                              ? cfg->tts_key
                              : (is_deepseek_tts ? fallback_api_key : NULL);
    if (use_key != NULL && use_key[0] != '\0') {
        char auth[VOICE_KEY_LEN + 16];
        snprintf(auth, sizeof(auth), "Bearer %s", use_key);
        (void)esp_http_client_set_header(client, "Authorization", auth);
    }
    (void)esp_http_client_set_header(client, "Content-Type", "application/json");

    const int64_t t_req = now_ms();
    const size_t blen = strlen(body);
    esp_err_t err = esp_http_client_open(client, (int)blen);
    if (err != ESP_OK || esp_http_client_write(client, body, (int)blen) != (int)blen) {
        free(body);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        ESP_LOGW(TAG, "HTTP TTS 请求失败");
        return;
    }
    free(body);

    (void)esp_http_client_fetch_headers(client);
    const int status = esp_http_client_get_status_code(client);
    if (status < 200 || status >= 300) {
        char err_body[192] = {0};
        const int er = esp_http_client_read(client, err_body, (int)sizeof(err_body) - 1);
        if (er > 0) {
            err_body[er] = '\0';
        }
        ESP_LOGW(TAG, "HTTP TTS 返回 %d: %s", status, err_body);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        return;
    }

    uint8_t *rx = heap_caps_malloc(4096 + 8, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *filt = heap_caps_malloc(2048 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *out16 = heap_caps_malloc(2048 * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    tts_stream_t *stream = heap_caps_calloc(1, sizeof(tts_stream_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (stream != NULL) {
        stream->ring = heap_caps_malloc(TTS_RING_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        stream->done_sem = xSemaphoreCreateBinary();
        stream->lock = (portMUX_TYPE)portMUX_INITIALIZER_UNLOCKED;
    }
    if (rx == NULL || filt == NULL || out16 == NULL || stream == NULL ||
        stream->ring == NULL || stream->done_sem == NULL) {
        heap_caps_free(rx);
        heap_caps_free(filt);
        heap_caps_free(out16);
        if (stream != NULL) {
            heap_caps_free(stream->ring);
            if (stream->done_sem != NULL) vSemaphoreDelete(stream->done_sem);
            heap_caps_free(stream);
        }
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        ESP_LOGE(TAG, "TTS 缓冲分配失败");
        return;
    }

    s_playing = true;
    s_barge_in = false;

    TaskHandle_t play_h = NULL;
    if (xTaskCreatePinnedToCoreWithCaps(
            tts_player_task, "tts_play", 4096, stream, VOICE_TASK_PRIO + 2,
            &play_h, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        s_playing = false;
        heap_caps_free(rx);
        heap_caps_free(filt);
        heap_caps_free(out16);
        heap_caps_free(stream->ring);
        vSemaphoreDelete(stream->done_sem);
        heap_caps_free(stream);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        ESP_LOGE(TAG, "创建 tts_play 任务失败");
        return;
    }

    uint32_t src_rate = is_deepseek_tts ? 24000u : VOICE_SAMPLE_RATE;
    uint16_t src_ch = 1;
    bool header_parsed = is_deepseek_tts;
    size_t carry = 0;
    double resamp_pos = 0.0;
    int16_t prev2 = 0;
    int16_t prev1 = 0;
    int16_t prev_filt = 0;
    int64_t first_chunk_ms = -1;

    while (!s_barge_in && !host_audio_is_streaming()) {
        const int r = esp_http_client_read(client, (char *)(rx + carry), 4096);
        if (r <= 0) {
            break;
        }
        net_host_activity(5000);
        if (first_chunk_ms < 0) {
            first_chunk_ms = now_ms() - t_req;
        }
        const size_t total = carry + (size_t)r;
        size_t off = 0;
        if (!header_parsed) {
            header_parsed = true;
            if (total >= 44 && memcmp(rx, "RIFF", 4) == 0 && memcmp(rx + 8, "WAVE", 4) == 0) {
                size_t p = 12;
                while (p + 8 <= total) {
                    const uint32_t csz = get_le32(rx + p + 4);
                    if (memcmp(rx + p, "fmt ", 4) == 0 && p + 24 <= total) {
                        src_ch = get_le16(rx + p + 10);
                        src_rate = get_le32(rx + p + 12);
                        if (src_ch == 0) src_ch = 1;
                        if (src_rate < 8000 || src_rate > 48000) src_rate = VOICE_SAMPLE_RATE;
                    } else if (memcmp(rx + p, "data", 4) == 0) {
                        off = p + 8;
                        break;
                    }
                    p += 8 + csz + (csz & 1u);
                }
            }
        }
        if (off >= total) {
            carry = 0;
            continue;
        }
        const size_t frame_bytes = sizeof(int16_t) * src_ch;
        const size_t avail = total - off;
        const size_t frames = avail / frame_bytes;
        const size_t rem = avail % frame_bytes;
        const int16_t *in_pcm = (const int16_t *)(rx + off);

        if (frames > 0) {
            /* 降采样前做 3-tap 低通抗混叠滤波（0.25/0.5/0.25），消除 8~12kHz 折叠杂音 */
            const bool do_lpf = (src_rate > VOICE_SAMPLE_RATE);
            for (size_t j = 0; j < frames; j++) {
                const int32_t x0 = (int32_t)in_pcm[j * src_ch];
                if (do_lpf) {
                    const int32_t xm2 = (j == 0) ? (int32_t)prev2 : ((j == 1) ? (int32_t)prev1 : (int32_t)in_pcm[(j - 2) * src_ch]);
                    const int32_t xm1 = (j == 0) ? (int32_t)prev1 : (int32_t)in_pcm[(j - 1) * src_ch];
                    filt[j] = (int16_t)((xm2 + (xm1 << 1) + x0) >> 2);
                } else {
                    filt[j] = (int16_t)x0;
                }
            }
            if (frames == 1) {
                prev2 = prev1;
                prev1 = in_pcm[0];
            } else {
                prev2 = in_pcm[(frames - 2) * src_ch];
                prev1 = in_pcm[(frames - 1) * src_ch];
            }

            const double step = (double)src_rate / (double)VOICE_SAMPLE_RATE;
            size_t out_n = 0;
            while (resamp_pos < (double)frames && out_n < 2048) {
                const size_t idx = (size_t)resamp_pos;
                const double frac = resamp_pos - (double)idx;
                const int16_t s0 = (idx == 0) ? prev_filt : filt[idx - 1];
                const int16_t s1 = filt[idx];
                double val = ((double)s0 + ((double)s1 - (double)s0) * frac) * (double)TTS_GAIN_HEADROOM;
                if (val > 32767.0) val = 32767.0;
                if (val < -32768.0) val = -32768.0;
                out16[out_n++] = (int16_t)val;
                resamp_pos += step;
            }
            prev_filt = filt[frames - 1];
            resamp_pos -= (double)frames;
            if (resamp_pos < 0.0) resamp_pos = 0.0;

            size_t pushed = 0;
            while (pushed < out_n && !s_barge_in && !host_audio_is_streaming()) {
                const size_t p = tts_ring_push(stream, out16 + pushed, out_n - pushed);
                pushed += p;
                if (pushed < out_n) {
                    vTaskDelay(pdMS_TO_TICKS(10));
                }
            }
        }

        if (rem > 0) {
            memmove(rx, rx + total - rem, rem);
        }
        carry = rem;
    }

    portENTER_CRITICAL(&stream->lock);
    stream->eof = true;
    if (s_barge_in || host_audio_is_streaming()) {
        stream->abort_req = true;
    }
    portEXIT_CRITICAL(&stream->lock);

    /* 等待 Core 1 播放任务把 PSRAM 缓冲自然播完并关功放 */
    (void)xSemaphoreTake(stream->done_sem, portMAX_DELAY);
    s_playing = false;

    const size_t played_out = stream->played_samples;
    const size_t underruns = stream->underruns;

    heap_caps_free(rx);
    heap_caps_free(filt);
    heap_caps_free(out16);
    heap_caps_free(stream->ring);
    vSemaphoreDelete(stream->done_sem);
    heap_caps_free(stream);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);
    ESP_LOGI(TAG, "%s TTS 播报完成（首包 %lld ms，%u 采样，源 %u Hz，欠载 %u 次）",
             is_deepseek_tts ? "DeepSeek" : "HTTP", (long long)first_chunk_ms,
             (unsigned)played_out, (unsigned)src_rate, (unsigned)underruns);
}

/* --------------------------------------------------------------------------
 * 网络工作任务（Core 0，16 KB @PSRAM）：ASR → Chat → 屏显 / 可选 TTS
 * -------------------------------------------------------------------------- */
static void voice_net_task(void *arg)
{
    (void)arg;
    char *transcript = heap_caps_malloc(256, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *cmd_buf = heap_caps_malloc(256, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    char *reply = heap_caps_malloc(768, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (transcript == NULL || cmd_buf == NULL || reply == NULL) {
        ESP_LOGE(TAG, "voice_net 内存分配失败");
        vTaskDelete(NULL);
    }

    for (;;) {
        voice_job_t job;
        if (xQueueReceive(s_job_queue, &job, pdMS_TO_TICKS(500)) != pdTRUE) {
            /* 检查 15 秒连续对话窗口是否自然超时回到待机 */
            if (s_awake_until_ms > 0 && now_ms() > s_awake_until_ms) {
                s_awake_until_ms = 0;
                voice_config_t cfg;
                get_cfg_copy(&cfg);
                if (cfg.enabled) {
                    set_voice_ui("idle", "说“大肥鱼”语音唤醒", true);
                }
            }
            continue;
        }

        s_busy_net = true;
        voice_config_t cfg;
        get_cfg_copy(&cfg);

        if (job.kind == VOICE_JOB_TEST_WAKE) {
            play_wake_sound_sync();
            s_busy_net = false;
            continue;
        }

        if (job.kind == VOICE_JOB_SPEAK_TEXT) {
            if (job.text != NULL && job.text[0] != '\0' &&
                !host_audio_is_streaming() &&
                now_ms() > s_awake_until_ms &&
                cfg.tts_endpoint[0] != '\0') {
                char api_key[VOICE_KEY_LEN] = { 0 };
                (void)voice_config_resolve_api_key(&cfg, api_key, sizeof(api_key));
                net_duty_wake(25);
                ESP_LOGI(TAG, "云推送语音播报: %.80s", job.text);
                play_optional_http_tts(&cfg, api_key, job.text);
            }
            heap_caps_free(job.text);
            s_busy_net = false;
            continue;
        }

        if (job.kind == VOICE_JOB_OFFLINE_EXIT) {
            handle_goodbye_reply();
            s_busy_net = false;
            continue;
        }

        if (job.kind == VOICE_JOB_WAKE_ONLY) {
            set_voice_ui("speaking", "我在", true);
            play_wake_sound_sync();
            s_awake_until_ms = now_ms() + VOICE_WAKE_WINDOW_MS;
            set_voice_ui("listening", "我在 · 请说出指令...", true);
            s_busy_net = false;
            continue;
        }

        /* VOICE_JOB_UTTERANCE */
        if (job.pcm == NULL || job.samples < VOICE_MIN_UTTER_SAMPLES) {
            heap_caps_free(job.pcm);
            s_busy_net = false;
            continue;
        }

        if (!cfg.enabled || host_audio_is_streaming()) {
            heap_caps_free(job.pcm);
            s_busy_net = false;
            continue;
        }

        char api_key[VOICE_KEY_LEN];
        if (!voice_config_resolve_api_key(&cfg, api_key, sizeof(api_key))) {
            set_voice_ui("error", "未配置 DeepSeek Key", true);
            heap_caps_free(job.pcm);
            s_busy_net = false;
            continue;
        }

        net_duty_wake(60);
        if (job.offline_woken) {
            set_voice_ui("speaking", "我在", true);
            play_wake_sound_sync();
        }
        set_voice_ui("thinking", "正在识别语音...", true);

        const int64_t t0 = now_ms();
        esp_err_t asr_err = deepseek_asr_call(&cfg, api_key, job.pcm, job.samples, transcript, 256);
        heap_caps_free(job.pcm);
        job.pcm = NULL;

        if (asr_err != ESP_OK) {
            set_voice_ui("error", "DeepSeek ASR 请求失败", true);
            vTaskDelay(pdMS_TO_TICKS(3000));
            if (now_ms() <= s_awake_until_ms) {
                set_voice_ui("listening", "请重新说出指令...", true);
            } else {
                set_voice_ui("idle", "说“大肥鱼”语音唤醒", true);
            }
            s_busy_net = false;
            continue;
        }

        ESP_LOGI(TAG, "DeepSeek ASR (%lld ms): \"%s\"", (long long)(now_ms() - t0), transcript);
        if (lock_state(200)) {
            (void)snprintf(s_status.last_transcript, sizeof(s_status.last_transcript), "%s", transcript);
            unlock_state();
        }

        if (transcript[0] == '\0') {
            if (now_ms() <= s_awake_until_ms) {
                set_voice_ui("listening", "没听清，请继续说出指令", true);
            } else {
                set_voice_ui("idle", "说“大肥鱼”语音唤醒", true);
            }
            s_busy_net = false;
            continue;
        }

        /* 解析唤醒词 / 退出词 / 指令正文 */
        const bool in_awake = (now_ms() <= s_awake_until_ms) || job.offline_woken;
        const bool has_wake = extract_wake_command(transcript, cmd_buf, 256);
        const char *command = NULL;
        if (has_wake) {
            if (cmd_buf[0] == '\0') {
                if (!job.offline_woken) {
                    set_voice_ui("speaking", "我在", true);
                    play_wake_sound_sync();
                }
                s_awake_until_ms = now_ms() + VOICE_WAKE_WINDOW_MS;
                set_voice_ui("listening", "我在 · 请说出指令...", true);
                s_busy_net = false;
                continue;
            }
            if (is_exit_phrase(cmd_buf)) {
                handle_goodbye_reply();
                s_busy_net = false;
                continue;
            }
            if (!job.offline_woken) {
                set_voice_ui("speaking", "我在", true);
                play_wake_sound_sync();
            }
            command = cmd_buf;
        } else if (in_awake) {
            if (is_exit_phrase(transcript)) {
                handle_goodbye_reply();
                s_busy_net = false;
                continue;
            }
            command = transcript;
        } else if (is_exit_phrase(transcript)) {
            handle_goodbye_reply();
            s_busy_net = false;
            continue;
        } else {
            /* asr_wake 模式下未命中唤醒词 */
            set_voice_ui("idle", "说“大肥鱼”语音唤醒", true);
            s_busy_net = false;
            continue;
        }

        char thinking_msg[196];
        snprintf(thinking_msg, sizeof(thinking_msg), "识别：%s", command);
        set_voice_ui("thinking", thinking_msg, true);

        const int64_t t1 = now_ms();
        esp_err_t chat_err = deepseek_chat_call(&cfg, api_key, command, reply, 768);
        if (chat_err != ESP_OK) {
            set_voice_ui("error", "DeepSeek 对话请求失败", true);
            vTaskDelay(pdMS_TO_TICKS(3000));
            if (now_ms() <= s_awake_until_ms) {
                set_voice_ui("listening", "请重新说出指令...", true);
            } else {
                set_voice_ui("idle", "说“大肥鱼”语音唤醒", true);
            }
            s_busy_net = false;
            continue;
        }

        ESP_LOGI(TAG, "DeepSeek Chat (%lld ms): \"%s\"", (long long)(now_ms() - t1), reply);
        if (lock_state(200)) {
            (void)snprintf(s_status.last_reply, sizeof(s_status.last_reply), "%s", reply);
            s_status.turns++;
            unlock_state();
        }

        set_voice_ui("speaking", reply, true);
        if (cfg.tts_endpoint[0] != '\0') {
            play_optional_http_tts(&cfg, api_key, reply);
        } else {
            /* 无网络 TTS 时在弹窗停留展示回答 */
            vTaskDelay(pdMS_TO_TICKS(4000));
        }

        if (cfg.continuous) {
            s_awake_until_ms = now_ms() + VOICE_WAKE_WINDOW_MS;
            /* 保留回复正文同时切回“收音中”提示，方便用户阅读并直接追问；说再见或 15s 超时自动关闭弹窗 */
            if (!s_barge_in) {
                set_voice_ui("listening", reply, true);
            }
        } else {
            if (cfg.tts_endpoint[0] != '\0' && !s_barge_in) {
                vTaskDelay(pdMS_TO_TICKS(2500));
            }
            s_awake_until_ms = 0;
            set_voice_ui("idle", "说“大肥鱼”语音唤醒", true);
        }
        s_busy_net = false;
    }
}

/* --------------------------------------------------------------------------
 * ESP-SR AFE 喂音任务（Core 1，8 KB @PSRAM）
 * -------------------------------------------------------------------------- */
static void voice_feed_task(void *arg)
{
    (void)arg;
    const int feed_chunk = s_afe_iface->get_feed_chunksize(s_afe_data);
    const int feed_ch = s_afe_iface->get_feed_channel_num(s_afe_data);
    int16_t *in_buf = heap_caps_malloc((size_t)(feed_chunk * feed_ch) * sizeof(int16_t),
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (in_buf == NULL) {
        ESP_LOGE(TAG, "voice_feed 缓冲分配失败");
        vTaskDelete(NULL);
    }
    ESP_LOGI(TAG, "voice_feed 启动（chunk=%d ch=%d）", feed_chunk, feed_ch);
    bool first_fed = false;

    for (;;) {
        voice_config_t cfg;
        get_cfg_copy(&cfg);
        if (!cfg.enabled || host_audio_is_streaming() || s_playing || s_busy_net) {
            vTaskDelay(pdMS_TO_TICKS(30));
            continue;
        }
        const int want = feed_chunk * feed_ch;
        if (bsp_audio_read(in_buf, want) != want) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        s_afe_iface->feed(s_afe_data, in_buf);
        if (!first_fed) {
            first_fed = true;
            ESP_LOGI(TAG, "voice_feed 首次喂音进入 ESP-SR AFE 成功");
        }
    }
}

static void feed_multinet_pcm(const int16_t *pcm, size_t n_samp, int mn_chunk,
                              int16_t *mn_acc, int *mn_acc_len,
                              bool is_awake, size_t cur_cap_len,
                              bool *woken_flag, size_t *woken_at, bool *exit_flag)
{
    if (s_multinet == NULL || s_mn_data == NULL || pcm == NULL || n_samp == 0) {
        return;
    }
    size_t off = 0;
    while (off < n_samp && !*woken_flag && !*exit_flag) {
        const size_t take = ((size_t)(mn_chunk - *mn_acc_len) < (n_samp - off))
                                ? (size_t)(mn_chunk - *mn_acc_len)
                                : (n_samp - off);
        memcpy(mn_acc + *mn_acc_len, pcm + off, take * sizeof(int16_t));
        *mn_acc_len += (int)take;
        off += take;
        if (*mn_acc_len >= mn_chunk) {
            esp_mn_state_t mn_st = s_multinet->detect(s_mn_data, mn_acc);
            *mn_acc_len = 0;
            if (mn_st == ESP_MN_STATE_DETECTED) {
                esp_mn_results_t *mr = s_multinet->get_results(s_mn_data);
                if (mr != NULL && mr->num > 0) {
                    const int cid = mr->command_id[0];
                    ESP_LOGI(TAG, "MultiNet7 离线命中: cmd=%d prob=%.2f str=%s raw=%s",
                             cid, (double)mr->prob[0], mr->string, mr->raw_string);
                    if (cid == MN_CMD_WAKE_DAFEIYU || cid == MN_CMD_WAKE_NIHAO_DAFEIYU) {
                        *woken_flag = true;
                        *woken_at = cur_cap_len;
                    } else if (cid == MN_CMD_EXIT_ZAIJIAN && (is_awake || mr->prob[0] >= 0.35f)) {
                        *exit_flag = true;
                    } else if (is_awake && (cid == MN_CMD_EXIT_BAIBAI ||
                                            cid == MN_CMD_EXIT_TUIXIA)) {
                        *exit_flag = true;
                    }
                }
                s_multinet->clean(s_mn_data);
            } else if (mn_st == ESP_MN_STATE_TIMEOUT) {
                s_multinet->clean(s_mn_data);
            }
        }
    }
}

/* --------------------------------------------------------------------------
 * ESP-SR AFE 取音 + MultiNet7 离线“牢大”唤醒任务（Core 1，16 KB @PSRAM）
 * -------------------------------------------------------------------------- */
static void voice_fetch_task(void *arg)
{
    (void)arg;
    const int mn_chunk = (s_multinet && s_mn_data) ? s_multinet->get_samp_chunksize(s_mn_data) : 512;
    int16_t *mn_acc = heap_caps_malloc((size_t)(mn_chunk * 2) * sizeof(int16_t),
                                       MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    int16_t *cap_pcm = heap_caps_malloc(VOICE_MAX_UTTER_SAMPLES * sizeof(int16_t),
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (mn_acc == NULL || cap_pcm == NULL) {
        ESP_LOGE(TAG, "voice_fetch 缓冲分配失败");
        vTaskDelete(NULL);
    }

    int mn_acc_len = 0;
    size_t cap_len = 0;
    bool in_speech = false;
    bool mn_woken_this_utter = false;
    bool mn_exit_this_utter = false;
    size_t mn_woken_at_sample = 0;
    size_t post_wake_voiced_samples = 0;
    float peak_vol_dbfs = -100.0f;
    int peak_out_abs = 0;
    int silence_frames = 0;
    bool prev_enabled = false;

    ESP_LOGI(TAG, "voice_fetch 启动（MultiNet chunk=%d，支持离线“牢大”唤醒）", mn_chunk);
    bool first_fetched = false;

    for (;;) {
        voice_config_t cfg;
        get_cfg_copy(&cfg);
        if (!cfg.enabled) {
            if (prev_enabled) {
                prev_enabled = false;
                s_awake_until_ms = 0;
                set_voice_ui("idle", "板端语音已关闭", false);
            }
            in_speech = false;
            cap_len = 0;
            mn_acc_len = 0;
            vTaskDelay(pdMS_TO_TICKS(60));
            continue;
        }
        if (!prev_enabled) {
            prev_enabled = true;
            set_voice_ui("idle", "说“大肥鱼”语音唤醒", true);
        }
        if (host_audio_is_streaming() || s_playing || s_busy_net) {
            in_speech = false;
            cap_len = 0;
            mn_acc_len = 0;
            if (s_multinet && s_mn_data) {
                s_multinet->clean(s_mn_data);
            }
            vTaskDelay(pdMS_TO_TICKS(40));
            continue;
        }

        afe_fetch_result_t *res = s_afe_iface->fetch_with_delay(s_afe_data, pdMS_TO_TICKS(100));
        if (res == NULL || res->ret_value == ESP_FAIL || res->data == NULL || res->data_size <= 0) {
            continue;
        }
        if (!first_fetched) {
            first_fetched = true;
            ESP_LOGI(TAG, "voice_fetch 首次取得 ESP-SR AFE 降噪输出（%d B, vol=%.1f dBFS）",
                     res->data_size, (double)res->data_volume);
        }

        const bool use_esp_sr_wake = (strcmp(cfg.wake_mode, "esp_sr") == 0) &&
                                     (s_multinet != NULL) && (s_mn_data != NULL);
        const bool is_awake = (now_ms() <= s_awake_until_ms);
        const size_t n_samp = (size_t)res->data_size / sizeof(int16_t);

        if (res->vad_state == VAD_SPEECH) {
            silence_frames = 0;
            if (!in_speech) {
                in_speech = true;
                cap_len = 0;
                mn_acc_len = 0;
                mn_woken_this_utter = false;
                mn_exit_this_utter = false;
                mn_woken_at_sample = 0;
                post_wake_voiced_samples = 0;
                peak_vol_dbfs = res->data_volume;
                peak_out_abs = 0;
                if (s_multinet && s_mn_data) {
                    s_multinet->clean(s_mn_data);
                }
                /* 拼接 AFE VAD 预滚缓冲，并第一时间喂给 MultiNet7，绝不丢失首字“牢” */
                if (res->vad_cache != NULL && res->vad_cache_size > 0) {
                    size_t cache_n = (size_t)res->vad_cache_size / sizeof(int16_t);
                    if (cache_n > VOICE_MAX_UTTER_SAMPLES) {
                        cache_n = VOICE_MAX_UTTER_SAMPLES;
                    }
                    memcpy(cap_pcm, res->vad_cache, cache_n * sizeof(int16_t));
                    cap_len = cache_n;
                    if (use_esp_sr_wake) {
                        feed_multinet_pcm(res->vad_cache, cache_n, mn_chunk, mn_acc, &mn_acc_len,
                                          is_awake, cap_len, &mn_woken_this_utter,
                                          &mn_woken_at_sample, &mn_exit_this_utter);
                    }
                }
                if (is_awake) {
                    set_voice_ui("listening", "正在收音...", true);
                }
            }
            if (res->data_volume > peak_vol_dbfs) {
                peak_vol_dbfs = res->data_volume;
            }
            for (size_t i = 0; i < n_samp; i++) {
                int a = (int)res->data[i];
                if (a < 0) a = -a;
                if (a > peak_out_abs) peak_out_abs = a;
            }

            /* 写入当前帧到 PSRAM 录音缓冲 */
            if (cap_len + n_samp <= VOICE_MAX_UTTER_SAMPLES) {
                memcpy(cap_pcm + cap_len, res->data, n_samp * sizeof(int16_t));
                cap_len += n_samp;
            }

            const bool was_woken = mn_woken_this_utter;
            /* 实时喂给 MultiNet7 检测“牢大”或退出词 */
            if (use_esp_sr_wake && !mn_woken_this_utter && !mn_exit_this_utter) {
                feed_multinet_pcm(res->data, n_samp, mn_chunk, mn_acc, &mn_acc_len,
                                  is_awake, cap_len, &mn_woken_this_utter,
                                  &mn_woken_at_sample, &mn_exit_this_utter);
            } else if (was_woken && res->data_volume >= -42.0f) {
                /* 仅累计唤醒后真正有说话能量的帧，不把 AFE 尾挂静音误判为一句话连说 */
                post_wake_voiced_samples += n_samp;
            }
            if (mn_exit_this_utter) {
                voice_job_t j = { .kind = VOICE_JOB_OFFLINE_EXIT };
                (void)xQueueSend(s_job_queue, &j, 0);
                in_speech = false;
                cap_len = 0;
                continue;
            }

            if (cap_len < VOICE_MAX_UTTER_SAMPLES) {
                continue;
            }
            /* 达到 10 秒上限，落入下方收句逻辑 */
        } else if (in_speech) {
            /* 句尾静音尾挂窗口：未命中前多给 12 帧（384ms）供 MultiNet7 收敛；已命中仅留 4 帧（128ms）提速响应 */
            if (cap_len + n_samp <= VOICE_MAX_UTTER_SAMPLES) {
                memcpy(cap_pcm + cap_len, res->data, n_samp * sizeof(int16_t));
                cap_len += n_samp;
            }
            if (use_esp_sr_wake && !mn_woken_this_utter && !mn_exit_this_utter) {
                feed_multinet_pcm(res->data, n_samp, mn_chunk, mn_acc, &mn_acc_len,
                                  is_awake, cap_len, &mn_woken_this_utter,
                                  &mn_woken_at_sample, &mn_exit_this_utter);
                if (mn_exit_this_utter) {
                    voice_job_t j = { .kind = VOICE_JOB_OFFLINE_EXIT };
                    (void)xQueueSend(s_job_queue, &j, 0);
                    in_speech = false;
                    cap_len = 0;
                    continue;
                }
            }
            silence_frames++;
            const int need_silence = mn_woken_this_utter ? 4 : 12;
            if (silence_frames < need_silence) {
                continue;
            }
        } else {
            continue;
        }

        /* ---- 一句话收尾：决定丢弃 / 本地纯唤醒 / 送 DeepSeek ASR ---- */
        in_speech = false;
        silence_frames = 0;
        const float out_peak_dbfs = (peak_out_abs > 0)
                                        ? (20.0f * log10f((float)peak_out_abs / 32768.0f))
                                        : -96.0f;
        const unsigned post_wake_ms = (unsigned)(post_wake_voiced_samples * 1000U / VOICE_SAMPLE_RATE);
        ESP_LOGI(TAG, "VAD 语音段结束: %.2fs 输入峰值 %.1f dBFS AGC后 %.1f dBFS woken=%d awake=%d post_wake=%ums",
                 (double)cap_len / (double)VOICE_SAMPLE_RATE, (double)peak_vol_dbfs,
                 (double)out_peak_dbfs, (int)mn_woken_this_utter, (int)is_awake, post_wake_ms);
        if (s_multinet && s_mn_data) {
            s_multinet->clean(s_mn_data);
        }

        if (!mn_woken_this_utter && cap_len < VOICE_MIN_UTTER_SAMPLES) {
            cap_len = 0;
            continue;
        }

        if (use_esp_sr_wake) {
            if (!is_awake && !mn_woken_this_utter) {
                /* 闲聊噪音未触发“牢大”，本地直接丢弃，零云端 API 消耗 */
                cap_len = 0;
                continue;
            }
            /* 无论待机还是窗口内，只要是纯喊“牢大”（唤醒后有效人声 < 450ms），均走本地 0 延迟 Man! 不耗 ASR */
            if (mn_woken_this_utter && post_wake_voiced_samples < (VOICE_SAMPLE_RATE * 45 / 100)) {
                voice_job_t j = { .kind = VOICE_JOB_WAKE_ONLY };
                (void)xQueueSend(s_job_queue, &j, 0);
                cap_len = 0;
                continue;
            }
        }

        int16_t *copy = heap_caps_malloc(cap_len * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (copy != NULL) {
            memcpy(copy, cap_pcm, cap_len * sizeof(int16_t));
            voice_job_t j = {
                .kind = VOICE_JOB_UTTERANCE,
                .pcm = copy,
                .samples = cap_len,
                .offline_woken = mn_woken_this_utter,
            };
            if (xQueueSend(s_job_queue, &j, 0) != pdTRUE) {
                heap_caps_free(copy);
            }
        }
        cap_len = 0;
    }
}

/* --------------------------------------------------------------------------
 * 公共 API
 * -------------------------------------------------------------------------- */
static volatile bool s_preloaded;

esp_err_t voice_engine_preload(void)
{
    if (s_preloaded) {
        return ESP_OK;
    }
    if (s_mux == NULL) {
        s_mux = xSemaphoreCreateMutex();
    }
    if (s_job_queue == NULL) {
        s_job_queue = xQueueCreate(4, sizeof(voice_job_t));
    }
    if (s_history == NULL) {
        s_history = heap_caps_calloc(VOICE_HISTORY_MAX_TURNS, sizeof(voice_turn_t),
                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (s_mux == NULL || s_job_queue == NULL || s_history == NULL) {
        return ESP_ERR_NO_MEM;
    }

    (void)voice_config_init();
    (void)voice_config_load(&s_cfg);
    bsp_audio_set_volume(s_cfg.volume);
    host_audio_register_barge_in_cb(voice_barge_in_cb);

    /* 在 Wi-Fi/BLE 启动前于 app_main（内部 DRAM 栈，200 KB 空闲）加载模型与构建 FST */
    s_models = esp_srmodel_init("model");
    if (s_models != NULL && s_models->num > 0) {
        ESP_LOGI(TAG, "ESP-SR model 分区加载成功，共 %d 个模型", s_models->num);
        afe_config_t *afe_cfg = afe_config_init("MM", s_models, AFE_TYPE_SR, AFE_MODE_LOW_COST);
        if (afe_cfg != NULL) {
            afe_cfg->aec_init = false;
            afe_cfg->se_init = true;
            afe_cfg->ns_init = true;
            afe_cfg->vad_init = true;
            afe_cfg->vad_mode = VAD_MODE_1;
            afe_cfg->vad_min_speech_ms = 64;
            afe_cfg->vad_min_noise_ms = 420;
            afe_cfg->vad_delay_ms = 192;
            afe_cfg->vad_energy_threshold = -44.0f;
            afe_cfg->wakenet_init = false;
            afe_cfg->agc_init = true;
            afe_cfg->agc_mode = AFE_AGC_MODE_WEBRTC;
            afe_cfg->agc_compression_gain_db = 15;
            afe_cfg->agc_target_level_dbfs = 3;
            afe_cfg->afe_linear_gain = 1.5f;
            afe_cfg->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
            afe_cfg->afe_perferred_core = 1;
            afe_cfg->afe_perferred_priority = VOICE_TASK_PRIO;

            afe_config_check(afe_cfg);
            afe_config_print(afe_cfg);
            s_afe_iface = esp_afe_handle_from_config(afe_cfg);
            if (s_afe_iface != NULL) {
                s_afe_data = s_afe_iface->create_from_config(afe_cfg);
            }
            afe_config_free(afe_cfg);
        }

        char *mn_name = esp_srmodel_filter(s_models, ESP_MN_PREFIX, ESP_MN_CHINESE);
        if (mn_name != NULL) {
            s_multinet = esp_mn_handle_from_name(mn_name);
            if (s_multinet != NULL) {
                s_mn_data = s_multinet->create(mn_name, 4500);
                if (s_mn_data != NULL) {
                    if (s_multinet->switch_loader_mode != NULL) {
                        s_multinet->switch_loader_mode(s_mn_data, ESP_MN_LOAD_FROM_PSRAM);
                    }
                    esp_mn_commands_alloc(s_multinet, s_mn_data);
                    esp_mn_commands_clear();
                    esp_mn_commands_add(MN_CMD_WAKE_DAFEIYU, "da fei yu");
                    esp_mn_commands_add(MN_CMD_WAKE_NIHAO_DAFEIYU, "ni hao da fei yu");
                    esp_mn_commands_add(MN_CMD_WAKE_NIHAO_DAFEIYU, "hai da fei yu");
                    esp_mn_commands_add(MN_CMD_WAKE_NIHAO_DAFEIYU, "ei da fei yu");
                    esp_mn_commands_add(MN_CMD_EXIT_ZAIJIAN, "zai jian");
                    esp_mn_commands_add(MN_CMD_EXIT_BAIBAI, "bai bai");
                    esp_mn_commands_add(MN_CMD_EXIT_TUIXIA, "tui xia");
                    esp_mn_error_t *mn_err = esp_mn_commands_update();
                    if (mn_err != NULL && mn_err->num > 0) {
                        ESP_LOGW(TAG, "MultiNet7 有 %d 条命令词解析失败", mn_err->num);
                    }
                    s_multinet->set_det_threshold(s_mn_data, 0.25f);
                    ESP_LOGI(TAG, "MultiNet7 (%s) 离线命令词已注册（阈值 0.25）：da fei yu / ni hao da fei yu / zai jian / bai bai / tui xia",
                             mn_name);
                }
            }
        }
        s_sr_ready = (s_afe_iface != NULL && s_afe_data != NULL && s_multinet != NULL && s_mn_data != NULL);
    } else {
        ESP_LOGW(TAG, "未检测到有效 model 分区，ESP-SR 离线唤醒暂未启用");
        s_sr_ready = false;
    }
    s_preloaded = true;
    return ESP_OK;
}

esp_err_t voice_engine_start(void)
{
    if (s_started) {
        return ESP_OK;
    }
    if (!s_preloaded) {
        esp_err_t perr = voice_engine_preload();
        if (perr != ESP_OK) {
            return perr;
        }
    }

    TaskHandle_t net_h = NULL;
    BaseType_t ok = xTaskCreatePinnedToCoreWithCaps(
        voice_net_task, "voice_net", VOICE_NET_STACK_BYTES,
        NULL, VOICE_TASK_PRIO, &net_h, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);

    if (s_afe_iface != NULL && s_afe_data != NULL) {
        TaskHandle_t feed_h = NULL;
        TaskHandle_t fetch_h = NULL;
        ok = ok == pdPASS &&
             xTaskCreatePinnedToCoreWithCaps(
                 voice_feed_task, "voice_feed", VOICE_FEED_STACK_BYTES,
                 NULL, VOICE_TASK_PRIO + 1, &feed_h, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS &&
             xTaskCreatePinnedToCoreWithCaps(
                 voice_fetch_task, "voice_fetch", VOICE_FETCH_STACK_BYTES,
                 NULL, VOICE_TASK_PRIO, &fetch_h, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
    }

    s_started = (ok == pdPASS);
    if (s_started && s_cfg.enabled) {
        set_voice_ui("idle", s_sr_ready ? "说“大肥鱼”语音唤醒" : "等待烧录 ESP-SR 模型", true);
    }
    ESP_LOGI(TAG, "板端独立语音引擎启动%s（sr_ready=%d, enabled=%d）",
             s_started ? "成功" : "失败", (int)s_sr_ready, (int)s_cfg.enabled);
    return s_started ? ESP_OK : ESP_ERR_NO_MEM;
}

void voice_engine_reload_config(void)
{
    voice_config_t next;
    (void)voice_config_load(&next);
    if (lock_state(200)) {
        s_cfg = next;
        unlock_state();
    }
    bsp_audio_set_volume(next.volume);
    if (!next.enabled) {
        s_awake_until_ms = 0;
        set_voice_ui("idle", "板端语音已关闭", false);
    } else if (s_started) {
        set_voice_ui("idle", s_sr_ready ? "说“大肥鱼”语音唤醒" : "请先烧录 ESP-SR 模型", true);
    }
    ESP_LOGI(TAG, "板端语音配置已热重载: enabled=%d mode=%s model=%s vol=%u",
             (int)next.enabled, next.wake_mode, next.chat_model, (unsigned)next.volume);
}

void voice_engine_clear_history(void)
{
    if (lock_state(200)) {
        s_history_count = 0;
        unlock_state();
    }
    ESP_LOGI(TAG, "板端多轮对话历史已清空");
}

bool voice_engine_test_wake(void)
{
    if (!s_started || s_job_queue == NULL || host_audio_is_streaming()) {
        return false;
    }
    voice_job_t j = { .kind = VOICE_JOB_TEST_WAKE };
    return xQueueSend(s_job_queue, &j, 0) == pdTRUE;
}

bool voice_engine_speak_async(const char *text)
{
    if (!s_started || s_job_queue == NULL || text == NULL || text[0] == '\0' ||
        host_audio_is_streaming() || s_busy_net || s_playing || now_ms() <= s_awake_until_ms) {
        return false;
    }
    const size_t n = strlen(text);
    const size_t cap = (n < 440) ? (n + 1) : 441;
    char *copy = heap_caps_malloc(cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (copy == NULL) {
        return false;
    }
    (void)strlcpy(copy, text, cap);
    voice_job_t j = { .kind = VOICE_JOB_SPEAK_TEXT, .text = copy };
    if (xQueueSend(s_job_queue, &j, 0) != pdTRUE) {
        heap_caps_free(copy);
        return false;
    }
    return true;
}

void voice_engine_get_status(voice_runtime_status_t *out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (lock_state(200)) {
        *out = s_status;
        out->enabled = s_cfg.enabled;
        out->sr_ready = s_sr_ready;
        out->awake = (now_ms() <= s_awake_until_ms);
        unlock_state();
    }
}

/* --------------------------------------------------------------------------
 * ESP-SR 2.6.1 MultiNet7 (libmultinet.a / rnnt_decoder.c) Use-After-Free 补丁
 *
 * 实测 Flash coredump 根因：
 *   multinet7_quantized.c::beam_search_with_fst() 连续调用：
 *     1. model->finished = rnnt_beams_add_to_finished(model->beams, model->finished);
 *     2. rnnt_beams_remove_finished(model->beams);
 *   在原始 rnnt_beams_add_to_finished() 中，对 is_finished != 0 的 path 直接调用
 *   rnnt_beams_append(finished, path, 1)。当 finished 中已存在同 (state_id, command_id)
 *   的路径时，rnnt_beams_append 会把分数合并并立即 cfree(path->tokens) + cfree(path)，
 *   却未清空 model->beams->paths[i]。紧接着 rnnt_beams_remove_finished() 再次解引用
 *   已释放的 path->is_finished（偏移 +32）。
 *   由于 rnnt_path_t（40 B）与 cJSON（40 B）共用 PSRAM 堆，当 Core 0 上 httpd 处理
 *   /api/state 恰在两步之间通过 calloc 复用同一 40 B 块并清零 +32，
 *   rnnt_beams_remove_finished 会误判其未结束而保留悬空指针；cJSON_Delete 释放后，
 *   TLSF 将空闲链表指针写入偏移 +4（state_id），下一帧 rnnt_beam_search_with_fst
 *   越界索引 fst->states[state_id] 导致 LoadProhibited (excvaddr=0x8) 崩溃。
 *
 * 通过链接器 -Wl,--wrap=rnnt_beams_add_to_finished / --wrap=rnnt_beams_remove_finished
 * 在把 path 移交 finished 前先将 beams->paths[i] 置 NULL，并在 remove 阶段跳过 NULL，
 * 彻底消除跨核释放后使用（UAF）竞态。
 * -------------------------------------------------------------------------- */
typedef struct {
    int *tokens;        /* +0  */
    int state_id;       /* +4  */
    int command_id;     /* +8  */
    float log_prob;     /* +12 */
    int len;            /* +16 */
    int capacity;       /* +20 */
    int need_update;    /* +24 */
    int blank_count;    /* +28 */
    int is_finished;    /* +32 */
    int reserved_36;    /* +36 */
} esp_sr_rnnt_path_t;

typedef struct {
    esp_sr_rnnt_path_t **paths; /* +0 */
    int size;                   /* +4 */
    int capacity;               /* +8 */
} esp_sr_rnnt_beams_t;

_Static_assert(sizeof(esp_sr_rnnt_path_t) == 40, "esp_sr_rnnt_path_t layout mismatch");
_Static_assert(sizeof(esp_sr_rnnt_beams_t) == 12, "esp_sr_rnnt_beams_t layout mismatch");

extern esp_sr_rnnt_beams_t *rnnt_beams_append(esp_sr_rnnt_beams_t *beams,
                                              esp_sr_rnnt_path_t *path,
                                              int use_fst);

esp_sr_rnnt_beams_t *__wrap_rnnt_beams_add_to_finished(esp_sr_rnnt_beams_t *beams,
                                                       esp_sr_rnnt_beams_t *finished)
{
    if (finished != NULL && finished->paths != NULL) {
        for (int i = 0; i < finished->size; i++) {
            if (finished->paths[i] != NULL) {
                finished->paths[i]->blank_count++;
            }
        }
    }
    if (beams != NULL && beams->paths != NULL) {
        for (int i = 0; i < beams->size; i++) {
            esp_sr_rnnt_path_t *p = beams->paths[i];
            if (p != NULL && p->is_finished != 0) {
                /* 所有权转交给 finished（可能被合并并释放），先清空原槽位防止 UAF */
                beams->paths[i] = NULL;
                finished = rnnt_beams_append(finished, p, 1);
            }
        }
    }
    return finished;
}

esp_sr_rnnt_beams_t *__wrap_rnnt_beams_remove_finished(esp_sr_rnnt_beams_t *beams)
{
    if (beams == NULL || beams->paths == NULL || beams->size <= 0) {
        return beams;
    }
    int write_idx = 0;
    for (int i = 0; i < beams->size; i++) {
        esp_sr_rnnt_path_t *p = beams->paths[i];
        if (p != NULL && p->is_finished == 0) {
            if (write_idx != i) {
                beams->paths[write_idx] = p;
                beams->paths[i] = NULL;
            }
            write_idx++;
        } else {
            beams->paths[i] = NULL;
        }
    }
    beams->size = write_idx;
    return beams;
}

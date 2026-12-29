/**
 * @file host_audio.c
 * @brief 板载语音链路（16 kHz 原生采样 + 自适应双麦前端 + 80Hz 高通 + 板端 VAD 静默门控
 *        + 内置 0 延迟 wake_man.wav + EAV1 type 0~9 全双工/事件协议）。
 *
 * 架构要点：
 *   - ES7210 / ES8311 统一工作在 16 kHz / 16-bit，彻底消除 24kHz↔16kHz 线性重采样失真；
 *   - 上行：自适应双麦相干叠加（仅当副麦有效且同相时合并）→ 80 Hz 一阶高通去直流
 *          → 自适应底噪滞回 VAD（300 ms 预滚 + 540 ms 尾挂），静默期停发 UDP 包省带宽；
 *          人声起止发送带 HMAC-SHA256 签名的 SpeechStart(7) / SpeechEnd(8)；
 *   - 下行：Opus 16 kHz 解码直驱 ES8311，收尾做 10 ms 静音淡出防 PA 爆破音；
 *          收到上位机签名 WakeEvent(6) 时本地 0 延迟播放内置/SD 卡 wake_man.wav；
 *   - 所有控制包（type 1/2/4/5/6/7/8/9）统一使用 32 字节 HMAC-SHA256 签名，
 *     SHA 缓冲强制使用内部 DRAM，Opus 任务栈放 PSRAM（36 KB / 32 KB）。
 */

#include "host_audio.h"

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "bsp_audio.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "net_services.h"
#include "opus.h"
#include "psa/crypto.h"
#include "web_server.h"

#define AUDIO_MAGIC              0x31564145U /* "EAV1" */
#define AUDIO_TYPE_MIC           0
#define AUDIO_TYPE_START         1
#define AUDIO_TYPE_PLAY_BEGIN    2
#define AUDIO_TYPE_PLAY_FRAME    3
#define AUDIO_TYPE_PLAY_END      4
#define AUDIO_TYPE_STOP          5
#define AUDIO_TYPE_WAKE_EVENT    6
#define AUDIO_TYPE_SPEECH_START  7
#define AUDIO_TYPE_SPEECH_END    8
#define AUDIO_TYPE_BARGE_IN      9

#define AUDIO_FLAG_OPUS_16K      1
#define AUDIO_HEADER_SIZE        12
#define AUDIO_HMAC_SIZE          32
#define AUDIO_FRAME_SAMPLES      960   /* 60 ms @ 16 kHz */
#define AUDIO_MAX_PAYLOAD        512
#define AUDIO_FADE_SAMPLES       160   /* 10 ms @ 16 kHz 防爆破音 */

/* 板端自适应 VAD 参数 */
#define AUDIO_VAD_PREROLL_FRAMES   5   /* 300 ms 预滚 */
#define AUDIO_VAD_HANGOVER_FRAMES  9   /* 540 ms 静默尾挂后发 SpeechEnd */
#define AUDIO_VAD_MAX_SPEECH_FR    200 /* 最长 12 秒强制截断 */
#define AUDIO_WARMUP_FRAMES        3   /* 会话建立后先发 3 帧兼容旧上位机 _firstFrame 握手 */
#define AUDIO_HPF_ALPHA            0.96953125f /* ~80 Hz 一阶高通 @ 16 kHz */
#define AUDIO_NOISE_MIN            0.0015f
#define AUDIO_NOISE_MAX            0.0250f
#define AUDIO_NOISE_INIT           0.0040f

/* libopus 以 -DUSE_ALLOCA 编译，60ms 16kHz 编解码在栈上分配 16~26KB 临时数组；
 * 栈位于 8MB PSRAM，给足 32KB/36KB 彻底避免爆栈，零内部 RAM 开销。 */
#define AUDIO_RX_STACK_BYTES     32768
#define AUDIO_TX_STACK_BYTES     36864
#define AUDIO_TASK_PRIO          4

#define WAKE_WAV_SD_PATH         "/sdcard/audio/wake_wozai.wav"
#define EXIT_WAV_SD_PATH         "/sdcard/audio/mamba_out.wav"

extern const uint8_t wake_wozai_wav_start[] asm("_binary_wake_wozai_wav_start");
extern const uint8_t wake_wozai_wav_end[]   asm("_binary_wake_wozai_wav_end");
extern const uint8_t mamba_out_wav_start[]  asm("_binary_mamba_out_wav_start");
extern const uint8_t mamba_out_wav_end[]    asm("_binary_mamba_out_wav_end");

static const char *TAG = "host_audio";
static int s_socket = -1;
static struct sockaddr_in s_peer;
static portMUX_TYPE s_audio_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_streaming;
static bool s_playing;
static volatile bool s_barge_in_req;
static uint32_t s_session_gen;
static uint32_t s_tx_sequence;
static uint32_t s_tx_ctrl_sequence;
static uint32_t s_rx_sequence;
static uint32_t s_ctrl_sequence;
static uint32_t s_last_start_sequence;
static bool (*s_external_barge_in_cb)(void);

static void put_le16(uint8_t *out, uint16_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
}

static void put_le32(uint8_t *out, uint32_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
    out[2] = (uint8_t)(value >> 16);
    out[3] = (uint8_t)(value >> 24);
}

static uint16_t get_le16(const uint8_t *in)
{
    return (uint16_t)in[0] | ((uint16_t)in[1] << 8);
}

static uint32_t get_le32(const uint8_t *in)
{
    return (uint32_t)in[0] | ((uint32_t)in[1] << 8) |
           ((uint32_t)in[2] << 16) | ((uint32_t)in[3] << 24);
}

/**
 * 使用内部 DRAM 缓冲计算 EAV1 12 字节包头的 HMAC-SHA256，避免硬件 SHA DMA 触碰 PSRAM。
 */
static bool compute_ctrl_hmac(const uint8_t *hdr12, uint8_t *dram_hdr, uint8_t *dram_tag)
{
    if (hdr12 == NULL || dram_hdr == NULL || dram_tag == NULL) {
        return false;
    }
    const char *token = NULL;
    if (web_server_admin_token(&token) != ESP_OK || token == NULL) {
        return false;
    }
    memcpy(dram_hdr, hdr12, AUDIO_HEADER_SIZE);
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
                              dram_hdr, AUDIO_HEADER_SIZE, dram_tag, AUDIO_HMAC_SIZE, &tag_len);
    }
    if (key != 0) {
        (void)psa_destroy_key(key);
    }
    psa_reset_key_attributes(&attributes);
    return psa == PSA_SUCCESS && tag_len == AUDIO_HMAC_SIZE;
}

static bool verify_ctrl_hmac(const uint8_t *datagram, size_t payload_length,
                             uint8_t *dram_hdr, uint8_t *dram_tag)
{
    if (payload_length != AUDIO_HMAC_SIZE ||
        !compute_ctrl_hmac(datagram, dram_hdr, dram_tag)) {
        return false;
    }
    volatile uint8_t diff = 0;
    for (size_t i = 0; i < AUDIO_HMAC_SIZE; i++) {
        diff |= (uint8_t)(dram_tag[i] ^ datagram[AUDIO_HEADER_SIZE + i]);
    }
    return diff == 0;
}

static bool send_signed_event(const struct sockaddr_in *peer, uint8_t type, uint32_t seq,
                              uint8_t *dram_hdr, uint8_t *dram_tag)
{
    if (s_socket < 0 || peer == NULL) {
        return false;
    }
    uint8_t pkt[AUDIO_HEADER_SIZE + AUDIO_HMAC_SIZE];
    pkt[0] = 'E';
    pkt[1] = 'A';
    pkt[2] = 'V';
    pkt[3] = '1';
    pkt[4] = type;
    pkt[5] = 0;
    put_le16(pkt + 6, AUDIO_HMAC_SIZE);
    put_le32(pkt + 8, seq);
    if (!compute_ctrl_hmac(pkt, dram_hdr, dram_tag)) {
        return false;
    }
    memcpy(pkt + AUDIO_HEADER_SIZE, dram_tag, AUDIO_HMAC_SIZE);
    return sendto(s_socket, pkt, sizeof(pkt), 0,
                  (const struct sockaddr *)peer, sizeof(*peer)) == (ssize_t)sizeof(pkt);
}

static uint32_t next_tx_ctrl_seq(void)
{
    uint32_t seq;
    portENTER_CRITICAL(&s_audio_mux);
    s_tx_ctrl_sequence = (s_tx_ctrl_sequence == UINT32_MAX) ? 1u : (s_tx_ctrl_sequence + 1u);
    seq = s_tx_ctrl_sequence;
    portEXIT_CRITICAL(&s_audio_mux);
    return seq;
}

static bool peer_matches(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

static void set_playing_state(bool playing)
{
    portENTER_CRITICAL(&s_audio_mux);
    s_playing = playing;
    if (playing) {
        s_barge_in_req = false;
    }
    portEXIT_CRITICAL(&s_audio_mux);
    bsp_audio_set_playing(playing);
}

static bool send_encoded_frame(OpusEncoder *encoder, const int16_t *pcm, uint8_t *packet,
                               const struct sockaddr_in *peer, uint32_t seq,
                               bool *wm_logged, uint32_t *send_errors)
{
    int encoded = opus_encode(encoder, pcm, AUDIO_FRAME_SAMPLES,
                              packet + AUDIO_HEADER_SIZE, AUDIO_MAX_PAYLOAD);
    if (wm_logged != NULL && !*wm_logged) {
        *wm_logged = true;
        ESP_LOGI(TAG, "audio_tx 首次编码完成，栈余量 %u/%u B",
                 (unsigned)uxTaskGetStackHighWaterMark(NULL), (unsigned)AUDIO_TX_STACK_BYTES);
    }
    if (encoded < 0) {
        ESP_LOGW(TAG, "Opus 编码失败: %d", encoded);
        return true;
    }
    put_le16(packet + 6, (uint16_t)encoded);
    put_le32(packet + 8, seq);
    if (sendto(s_socket, packet, AUDIO_HEADER_SIZE + encoded, 0,
               (const struct sockaddr *)peer, sizeof(*peer)) < 0) {
        const int err = errno;
        (*send_errors)++;
        if (err != ENOMEM && err != EAGAIN && err != EWOULDBLOCK && *send_errors >= 20) {
            ESP_LOGW(TAG, "麦克风 UDP 连续发送失败 %u 次（errno=%d），停止会话",
                     (unsigned)*send_errors, err);
            portENTER_CRITICAL(&s_audio_mux);
            if (s_streaming && peer_matches(&s_peer, peer)) {
                s_streaming = false;
            }
            portEXIT_CRITICAL(&s_audio_mux);
            set_playing_state(false);
            *send_errors = 0;
            return false;
        }
    } else {
        *send_errors = 0;
    }
    return true;
}

/**
 * 解析 RIFF/WAVE 头部，定位 16kHz 16-bit 单声道 PCM data 区块。
 */
static bool find_wav_pcm16_mono_16k(const uint8_t *buf, size_t len,
                                    const int16_t **out_pcm, size_t *out_samples)
{
    if (buf == NULL || len < 44 ||
        memcmp(buf, "RIFF", 4) != 0 || memcmp(buf + 8, "WAVE", 4) != 0) {
        return false;
    }
    bool fmt_ok = false;
    size_t pos = 12;
    while (pos + 8 <= len) {
        const uint32_t chunk_sz = get_le32(buf + pos + 4);
        const size_t data_pos = pos + 8;
        if (data_pos > len || chunk_sz > len - data_pos) {
            break;
        }
        if (memcmp(buf + pos, "fmt ", 4) == 0 && chunk_sz >= 16) {
            const uint16_t audio_fmt = get_le16(buf + data_pos);
            const uint16_t channels = get_le16(buf + data_pos + 2);
            const uint32_t rate = get_le32(buf + data_pos + 4);
            const uint16_t bits = get_le16(buf + data_pos + 14);
            fmt_ok = (audio_fmt == 1 && channels == 1 && rate == 16000 && bits == 16);
        } else if (memcmp(buf + pos, "data", 4) == 0 && fmt_ok) {
            *out_pcm = (const int16_t *)(buf + data_pos);
            *out_samples = chunk_sz / sizeof(int16_t);
            return *out_samples > 0;
        }
        pos = data_pos + chunk_sz + (chunk_sz & 1u);
    }
    return false;
}

/**
 * 本地 0 延迟播放 16 kHz 单声道 PCM WAV：优先 SD 卡路径，回退 Flash 内置资产。
 * 播放首尾自动加 10 ms 淡入淡出，消除功放开关爆破音。
 */
static void play_local_wav_sound(int16_t *stereo, const char *sd_path,
                                 const uint8_t *emb_start, const uint8_t *emb_end,
                                 const char *label)
{
    uint8_t *sd_buf = NULL;
    const int16_t *pcm = NULL;
    size_t total_samples = 0;

    FILE *f = (sd_path != NULL) ? fopen(sd_path, "rb") : NULL;
    if (f != NULL) {
        if (fseek(f, 0, SEEK_END) == 0) {
            const long sz = ftell(f);
            if (sz >= 44 && sz <= 256 * 1024 && fseek(f, 0, SEEK_SET) == 0) {
                sd_buf = heap_caps_malloc((size_t)sz, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (sd_buf != NULL && fread(sd_buf, 1, (size_t)sz, f) == (size_t)sz) {
                    if (!find_wav_pcm16_mono_16k(sd_buf, (size_t)sz, &pcm, &total_samples)) {
                        heap_caps_free(sd_buf);
                        sd_buf = NULL;
                    }
                } else {
                    heap_caps_free(sd_buf);
                    sd_buf = NULL;
                }
            }
        }
        (void)fclose(f);
    }

    if (pcm == NULL) {
        const size_t emb_len = (size_t)(emb_end - emb_start);
        if (!find_wav_pcm16_mono_16k(emb_start, emb_len, &pcm, &total_samples)) {
            ESP_LOGW(TAG, "内置 %s 格式无效", label ? label : "wav");
            return;
        }
    }

    set_playing_state(true);
    size_t offset = 0;
    while (offset < total_samples && !s_barge_in_req) {
        size_t chunk = total_samples - offset;
        if (chunk > AUDIO_FRAME_SAMPLES) {
            chunk = AUDIO_FRAME_SAMPLES;
        }
        for (size_t i = 0; i < chunk; i++) {
            const size_t idx = offset + i;
            float sample = (float)pcm[idx];
            if (idx < AUDIO_FADE_SAMPLES) {
                sample *= (float)idx / (float)AUDIO_FADE_SAMPLES;
            }
            if (total_samples - idx <= AUDIO_FADE_SAMPLES) {
                sample *= (float)(total_samples - idx - 1) / (float)AUDIO_FADE_SAMPLES;
            }
            int16_t s16 = (int16_t)sample;
            stereo[i * 2] = s16;
            stereo[i * 2 + 1] = s16;
        }
        if (chunk < AUDIO_FRAME_SAMPLES) {
            memset(stereo + chunk * 2, 0, (AUDIO_FRAME_SAMPLES - chunk) * 2 * sizeof(int16_t));
        }
        (void)bsp_audio_write(stereo, AUDIO_FRAME_SAMPLES * 2);
        offset += chunk;
    }
    /* 追加一帧静音尾缓冲再关 PA，避免截尾爆音 */
    memset(stereo, 0, AUDIO_FADE_SAMPLES * 2 * sizeof(int16_t));
    (void)bsp_audio_write(stereo, AUDIO_FADE_SAMPLES * 2);
    set_playing_state(false);
    const bool from_sd = (sd_buf != NULL);
    heap_caps_free(sd_buf);
    ESP_LOGI(TAG, "本地 0 延迟播报 %s 完成（%u 采样，来源：%s）",
             label ? label : "wav", (unsigned)total_samples, from_sd ? "SD" : "Flash");
}

static void play_local_wake_sound(int16_t *stereo)
{
    play_local_wav_sound(stereo, WAKE_WAV_SD_PATH, wake_wozai_wav_start, wake_wozai_wav_end, "wake_wozai.wav");
}

static void play_local_exit_sound(int16_t *stereo)
{
    play_local_wav_sound(stereo, EXIT_WAV_SD_PATH, mamba_out_wav_start, mamba_out_wav_end, "mamba_out.wav");
}

static void microphone_task(void *arg)
{
    (void)arg;
    int opus_err = 0;
    OpusEncoder *encoder = opus_encoder_create(16000, 1, OPUS_APPLICATION_VOIP, &opus_err);
    if (encoder == NULL || opus_err != OPUS_OK) {
        ESP_LOGE(TAG, "创建 Opus 编码器失败: %d", opus_err);
        vTaskDelete(NULL);
    }
    (void)opus_encoder_ctl(encoder, OPUS_SET_BITRATE(32000));
    (void)opus_encoder_ctl(encoder, OPUS_SET_COMPLEXITY(5));
    (void)opus_encoder_ctl(encoder, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));

    int16_t *stereo = heap_caps_malloc(AUDIO_FRAME_SAMPLES * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    int16_t *pcm = heap_caps_malloc(AUDIO_FRAME_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    int16_t *preroll = heap_caps_malloc(AUDIO_VAD_PREROLL_FRAMES * AUDIO_FRAME_SAMPLES * sizeof(int16_t),
                                        MALLOC_CAP_SPIRAM);
    uint8_t *packet = heap_caps_malloc(AUDIO_HEADER_SIZE + AUDIO_MAX_PAYLOAD, MALLOC_CAP_SPIRAM);
    uint8_t *dram_hdr = heap_caps_malloc(AUDIO_HEADER_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    uint8_t *dram_tag = heap_caps_malloc(AUDIO_HMAC_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (stereo == NULL || pcm == NULL || preroll == NULL || packet == NULL ||
        dram_hdr == NULL || dram_tag == NULL) {
        ESP_LOGE(TAG, "录音缓冲分配失败");
        heap_caps_free(stereo);
        heap_caps_free(pcm);
        heap_caps_free(preroll);
        heap_caps_free(packet);
        heap_caps_free(dram_hdr);
        heap_caps_free(dram_tag);
        opus_encoder_destroy(encoder);
        vTaskDelete(NULL);
    }
    packet[0] = 'E';
    packet[1] = 'A';
    packet[2] = 'V';
    packet[3] = '1';
    packet[4] = AUDIO_TYPE_MIC;
    packet[5] = AUDIO_FLAG_OPUS_16K;
    ESP_LOGI(TAG, "板载麦克风采集任务已启动（16 kHz 原生，栈 %u B @PSRAM）",
             (unsigned)AUDIO_TX_STACK_BYTES);

    uint32_t send_errors = 0;
    uint32_t last_gen = 0;
    int warmup_left = 0;
    bool wm_logged = false;
    bool dual_diag_logged = false;

    /* 80 Hz 一阶高通滤波器状态 */
    float hpf_prev_in = 0.0f;
    float hpf_prev_out = 0.0f;

    /* 板端自适应底噪滞回 VAD 状态 */
    float noise_floor = AUDIO_NOISE_INIT;
    bool in_speech = false;
    int silence_frames = 0;
    int speech_frames = 0;
    int preroll_head = 0;
    int preroll_count = 0;

    for (;;) {
        struct sockaddr_in peer;
        uint32_t gen = 0;
        bool active = false;
        bool playing = false;
        portENTER_CRITICAL(&s_audio_mux);
        active = s_streaming;
        playing = s_playing;
        gen = s_session_gen;
        if (active) {
            peer = s_peer;
        }
        portEXIT_CRITICAL(&s_audio_mux);

        if (!active) {
            send_errors = 0;
            in_speech = false;
            preroll_count = 0;
            preroll_head = 0;
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        int count = bsp_audio_read(stereo, AUDIO_FRAME_SAMPLES * 2);
        if (count < 0) {
            ESP_LOGW(TAG, "读取麦克风失败");
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        if (gen != last_gen) {
            last_gen = gen;
            warmup_left = AUDIO_WARMUP_FRAMES;
            in_speech = false;
            silence_frames = 0;
            speech_frames = 0;
            preroll_count = 0;
            preroll_head = 0;
            noise_floor = AUDIO_NOISE_INIT;
            hpf_prev_in = 0.0f;
            hpf_prev_out = 0.0f;
            dual_diag_logged = false;
        }

        /* 播报期间半双工静默门控，不上传回声并重置 VAD 缓冲 */
        if (playing) {
            in_speech = false;
            silence_frames = 0;
            speech_frames = 0;
            preroll_count = 0;
            preroll_head = 0;
            continue;
        }

        /* 1. 自适应双麦相干合并（检测副麦能量与相关性，防止副麦悬空或反相抵消人声） */
        double sum0 = 0.0, sum1 = 0.0, dot = 0.0;
        for (int i = 0; i < AUDIO_FRAME_SAMPLES; i++) {
            const double l = (double)stereo[i * 2];
            const double r = (double)stereo[i * 2 + 1];
            sum0 += l * l;
            sum1 += r * r;
            dot += l * r;
        }
        const float rms0 = (float)(sqrt(sum0 / AUDIO_FRAME_SAMPLES) / 32768.0);
        const float rms1 = (float)(sqrt(sum1 / AUDIO_FRAME_SAMPLES) / 32768.0);
        const double denom = sqrt(sum0 * sum1);
        const float corr = (denom > 1.0) ? (float)(dot / denom) : 0.0f;
        const bool use_dual = (rms1 > rms0 * 0.25f) && (corr > 0.20f);

        /* 2. 80 Hz 高通去直流滤波 + 计算帧 RMS */
        double filt_sum = 0.0;
        for (int i = 0; i < AUDIO_FRAME_SAMPLES; i++) {
            const int32_t raw = use_dual
                                    ? (((int32_t)stereo[i * 2] + (int32_t)stereo[i * 2 + 1]) >> 1)
                                    : (int32_t)stereo[i * 2];
            const float x = (float)raw;
            const float y = AUDIO_HPF_ALPHA * (hpf_prev_out + x - hpf_prev_in);
            hpf_prev_in = x;
            hpf_prev_out = y;
            float clamped = y;
            if (clamped > 32767.0f) {
                clamped = 32767.0f;
            } else if (clamped < -32768.0f) {
                clamped = -32768.0f;
            }
            const int16_t s16 = (int16_t)clamped;
            pcm[i] = s16;
            filt_sum += (double)s16 * (double)s16;
        }
        const float rms = (float)(sqrt(filt_sum / AUDIO_FRAME_SAMPLES) / 32768.0);

        /* 3. 会话前 3 帧预热直发（保证新老上位机握手秒通并建立初始底噪） */
        if (warmup_left > 0) {
            warmup_left--;
            if (rms < AUDIO_NOISE_MAX) {
                noise_floor = noise_floor * 0.7f + rms * 0.3f;
                if (noise_floor < AUDIO_NOISE_MIN) noise_floor = AUDIO_NOISE_MIN;
            }
            uint32_t seq;
            portENTER_CRITICAL(&s_audio_mux);
            seq = ++s_tx_sequence;
            portEXIT_CRITICAL(&s_audio_mux);
            (void)send_encoded_frame(encoder, pcm, packet, &peer, seq, &wm_logged, &send_errors);
            continue;
        }

        /* 4. 板端自适应滞回 VAD 门控（静默期不发 UDP 包，人声起止发 SpeechStart/End） */
        const float start_thr = fmaxf(0.0080f, noise_floor * 2.5f);
        const float cont_thr = fmaxf(0.0050f, noise_floor * 1.6f);

        if (!in_speech) {
            memcpy(preroll + preroll_head * AUDIO_FRAME_SAMPLES, pcm,
                   AUDIO_FRAME_SAMPLES * sizeof(int16_t));
            preroll_head = (preroll_head + 1) % AUDIO_VAD_PREROLL_FRAMES;
            if (preroll_count < AUDIO_VAD_PREROLL_FRAMES) {
                preroll_count++;
            }

            if (rms < start_thr) {
                noise_floor = noise_floor * 0.92f + rms * 0.08f;
                if (noise_floor < AUDIO_NOISE_MIN) noise_floor = AUDIO_NOISE_MIN;
                if (noise_floor > AUDIO_NOISE_MAX) noise_floor = AUDIO_NOISE_MAX;
                continue;
            }

            if (!dual_diag_logged) {
                dual_diag_logged = true;
                ESP_LOGI(TAG, "双麦诊断: ch0=%.4f ch1=%.4f corr=%.2f -> %s (底噪 %.4f)",
                         rms0, rms1, corr, use_dual ? "双麦相干合并" : "左麦单通道", noise_floor);
            }

            in_speech = true;
            silence_frames = 0;
            speech_frames = 0;
            (void)send_signed_event(&peer, AUDIO_TYPE_SPEECH_START, next_tx_ctrl_seq(),
                                    dram_hdr, dram_tag);

            /* 按时间顺序刷出 300 ms 预滚帧（包含当前触发帧） */
            const int start_idx = (preroll_head - preroll_count + AUDIO_VAD_PREROLL_FRAMES) %
                                  AUDIO_VAD_PREROLL_FRAMES;
            for (int k = 0; k < preroll_count; k++) {
                const int slot = (start_idx + k) % AUDIO_VAD_PREROLL_FRAMES;
                uint32_t seq;
                portENTER_CRITICAL(&s_audio_mux);
                seq = ++s_tx_sequence;
                portEXIT_CRITICAL(&s_audio_mux);
                if (!send_encoded_frame(encoder, preroll + slot * AUDIO_FRAME_SAMPLES,
                                        packet, &peer, seq, &wm_logged, &send_errors)) {
                    in_speech = false;
                    break;
                }
                speech_frames++;
            }
            preroll_count = 0;
            preroll_head = 0;
            continue;
        }

        /* 语音进行中：实时编码发送 */
        uint32_t seq;
        portENTER_CRITICAL(&s_audio_mux);
        seq = ++s_tx_sequence;
        portEXIT_CRITICAL(&s_audio_mux);
        if (!send_encoded_frame(encoder, pcm, packet, &peer, seq, &wm_logged, &send_errors)) {
            in_speech = false;
            continue;
        }
        speech_frames++;
        if (rms >= cont_thr) {
            silence_frames = 0;
        } else {
            silence_frames++;
        }
        if (silence_frames >= AUDIO_VAD_HANGOVER_FRAMES || speech_frames >= AUDIO_VAD_MAX_SPEECH_FR) {
            in_speech = false;
            silence_frames = 0;
            speech_frames = 0;
            (void)send_signed_event(&peer, AUDIO_TYPE_SPEECH_END, next_tx_ctrl_seq(),
                                    dram_hdr, dram_tag);
        }
    }
}

static void play_payload(const uint8_t *payload, uint16_t payload_length, OpusDecoder *decoder,
                         int16_t *pcm, int16_t *stereo, bool *wm_logged, bool *first_frame)
{
    int decoded = opus_decode(decoder, payload, payload_length, pcm, AUDIO_FRAME_SAMPLES, 0);
    if (wm_logged != NULL && !*wm_logged) {
        *wm_logged = true;
        ESP_LOGI(TAG, "audio_rx 首次解码完成，栈余量 %u/%u B",
                 (unsigned)uxTaskGetStackHighWaterMark(NULL), (unsigned)AUDIO_RX_STACK_BYTES);
    }
    if (decoded < 0) {
        ESP_LOGW(TAG, "Opus 解码失败: %d", decoded);
        return;
    }
    if (decoded != AUDIO_FRAME_SAMPLES) {
        ESP_LOGW(TAG, "忽略非 60 ms 播放帧: %d", decoded);
        return;
    }
    /* 原生 16 kHz 直出双声道，首帧加 10 ms 淡入消除起播爆音 */
    const bool do_fade_in = (first_frame != NULL && *first_frame);
    if (first_frame != NULL) {
        *first_frame = false;
    }
    for (int i = 0; i < AUDIO_FRAME_SAMPLES; i++) {
        int16_t s = pcm[i];
        if (do_fade_in && i < AUDIO_FADE_SAMPLES) {
            s = (int16_t)((int32_t)s * i / AUDIO_FADE_SAMPLES);
        }
        stereo[i * 2] = s;
        stereo[i * 2 + 1] = s;
    }
    (void)bsp_audio_write(stereo, AUDIO_FRAME_SAMPLES * 2);
}

static void playback_task(void *arg)
{
    (void)arg;
    int opus_err = 0;
    OpusDecoder *decoder = opus_decoder_create(16000, 1, &opus_err);
    int16_t *pcm = heap_caps_malloc(AUDIO_FRAME_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    int16_t *stereo = heap_caps_malloc(AUDIO_FRAME_SAMPLES * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    uint8_t *datagram = heap_caps_malloc(AUDIO_HEADER_SIZE + AUDIO_MAX_PAYLOAD, MALLOC_CAP_SPIRAM);
    uint8_t *dram_hdr = heap_caps_malloc(AUDIO_HEADER_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    uint8_t *dram_tag = heap_caps_malloc(AUDIO_HMAC_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (decoder == NULL || opus_err != OPUS_OK || pcm == NULL || stereo == NULL ||
        datagram == NULL || dram_hdr == NULL || dram_tag == NULL) {
        ESP_LOGE(TAG, "初始化 Opus 播放失败");
        heap_caps_free(pcm);
        heap_caps_free(stereo);
        heap_caps_free(datagram);
        heap_caps_free(dram_hdr);
        heap_caps_free(dram_tag);
        if (decoder != NULL) {
            opus_decoder_destroy(decoder);
        }
        vTaskDelete(NULL);
    }

    bool wm_logged = false;
    bool first_play_frame = true;
    for (;;) {
        struct sockaddr_in from;
        socklen_t from_len = sizeof(from);
        int length = recvfrom(s_socket, datagram, AUDIO_HEADER_SIZE + AUDIO_MAX_PAYLOAD, 0,
                              (struct sockaddr *)&from, &from_len);
        if (length < AUDIO_HEADER_SIZE || get_le32(datagram) != AUDIO_MAGIC) {
            continue;
        }
        uint8_t type = datagram[4];
        uint16_t payload_length = get_le16(datagram + 6);
        if (length != AUDIO_HEADER_SIZE + payload_length) {
            continue;
        }
        const uint32_t seq = get_le32(datagram + 8);
        if (type == AUDIO_TYPE_START) {
            if (seq == 0 || (s_last_start_sequence != 0 && (int32_t)(seq - s_last_start_sequence) <= 0) ||
                !verify_ctrl_hmac(datagram, payload_length, dram_hdr, dram_tag)) {
                ESP_LOGW(TAG, "拒绝未鉴权或重放的音频 START 请求（seq=%u）", (unsigned)seq);
                continue;
            }
            s_last_start_sequence = seq;
            s_ctrl_sequence = seq;
            portENTER_CRITICAL(&s_audio_mux);
            memcpy(&s_peer, &from, sizeof(s_peer));
            s_tx_sequence = 0;
            s_session_gen++;
            s_streaming = true;
            portEXIT_CRITICAL(&s_audio_mux);
            net_duty_wake(300);
            net_host_activity(3600000);
            ESP_LOGI(TAG, "音频会话开始，对端端口 %u", (unsigned)ntohs(from.sin_port));
            datagram[4] = AUDIO_TYPE_START;
            datagram[5] = 0;
            put_le16(datagram + 6, 0);
            put_le32(datagram + 8, seq);
            (void)sendto(s_socket, datagram, AUDIO_HEADER_SIZE, 0,
                         (struct sockaddr *)&from, from_len);
            continue;
        }
        bool streaming = false;
        struct sockaddr_in cur_peer;
        portENTER_CRITICAL(&s_audio_mux);
        streaming = s_streaming;
        cur_peer = s_peer;
        portEXIT_CRITICAL(&s_audio_mux);
        if (!streaming || !peer_matches(&from, &cur_peer)) {
            continue;
        }
        if (type == AUDIO_TYPE_STOP) {
            if (seq == 0 || (int32_t)(seq - s_ctrl_sequence) <= 0 ||
                !verify_ctrl_hmac(datagram, payload_length, dram_hdr, dram_tag)) {
                ESP_LOGW(TAG, "拒绝未鉴权或重放的音频 STOP 请求");
                continue;
            }
            s_ctrl_sequence = seq;
            portENTER_CRITICAL(&s_audio_mux);
            s_streaming = false;
            portEXIT_CRITICAL(&s_audio_mux);
            set_playing_state(false);
            ESP_LOGI(TAG, "音频会话结束，audio_rx 栈余量 %u/%u B",
                     (unsigned)uxTaskGetStackHighWaterMark(NULL), (unsigned)AUDIO_RX_STACK_BYTES);
            continue;
        }
        if (type == AUDIO_TYPE_WAKE_EVENT) {
            if (seq == 0 || (int32_t)(seq - s_ctrl_sequence) <= 0 ||
                !verify_ctrl_hmac(datagram, payload_length, dram_hdr, dram_tag)) {
                ESP_LOGW(TAG, "拒绝未鉴权或重放的音频 WAKE_EVENT 请求");
                continue;
            }
            s_ctrl_sequence = seq;
            /* 先回签 ACK 告知上位机板端已接管本地播报，再 0 延迟播放本地 wake_man.wav */
            (void)send_signed_event(&cur_peer, AUDIO_TYPE_WAKE_EVENT, seq, dram_hdr, dram_tag);
            play_local_wake_sound(stereo);
            continue;
        }
        if (type == AUDIO_TYPE_PLAY_BEGIN) {
            if (seq == 0 || (int32_t)(seq - s_ctrl_sequence) <= 0 ||
                !verify_ctrl_hmac(datagram, payload_length, dram_hdr, dram_tag)) {
                ESP_LOGW(TAG, "拒绝未鉴权或重放的音频 PLAY_BEGIN 请求");
                continue;
            }
            s_ctrl_sequence = seq;
            opus_decoder_ctl(decoder, OPUS_RESET_STATE);
            s_rx_sequence = 0;
            first_play_frame = true;
            s_barge_in_req = false;
            set_playing_state(true);
        } else if (type == AUDIO_TYPE_PLAY_END) {
            if (seq == 0 || (int32_t)(seq - s_ctrl_sequence) <= 0 ||
                !verify_ctrl_hmac(datagram, payload_length, dram_hdr, dram_tag)) {
                ESP_LOGW(TAG, "拒绝未鉴权或重放的音频 PLAY_END 请求");
                continue;
            }
            s_ctrl_sequence = seq;
            if (s_playing) {
                /* 10 ms 静音尾冲刷 DMA 再关闭功放，消除咔哒声 */
                memset(stereo, 0, AUDIO_FADE_SAMPLES * 2 * sizeof(int16_t));
                (void)bsp_audio_write(stereo, AUDIO_FADE_SAMPLES * 2);
                set_playing_state(false);
            }
            s_barge_in_req = false;
        } else if (type == AUDIO_TYPE_PLAY_FRAME && datagram[5] == AUDIO_FLAG_OPUS_16K &&
                   payload_length <= AUDIO_MAX_PAYLOAD) {
            if (!s_barge_in_req && (int32_t)(seq - s_rx_sequence) > 0) {
                s_rx_sequence = seq;
                play_payload(datagram + AUDIO_HEADER_SIZE, payload_length,
                             decoder, pcm, stereo, &wm_logged, &first_play_frame);
            }
        }
    }
}

bool host_audio_is_streaming(void)
{
    bool active;
    portENTER_CRITICAL(&s_audio_mux);
    active = s_streaming;
    portEXIT_CRITICAL(&s_audio_mux);
    return active;
}

bool host_audio_play_local_wake(void)
{
    int16_t *stereo = heap_caps_malloc(AUDIO_FRAME_SAMPLES * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (stereo == NULL) {
        return false;
    }
    play_local_wake_sound(stereo);
    heap_caps_free(stereo);
    return true;
}

bool host_audio_play_local_exit(void)
{
    int16_t *stereo = heap_caps_malloc(AUDIO_FRAME_SAMPLES * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    if (stereo == NULL) {
        return false;
    }
    play_local_exit_sound(stereo);
    heap_caps_free(stereo);
    return true;
}

void host_audio_register_barge_in_cb(bool (*cb)(void))
{
    s_external_barge_in_cb = cb;
}

bool host_audio_trigger_barge_in(void)
{
    bool playing = false;
    bool streaming = false;
    struct sockaddr_in peer;
    portENTER_CRITICAL(&s_audio_mux);
    playing = s_playing;
    streaming = s_streaming;
    peer = s_peer;
    if (playing) {
        s_barge_in_req = true;
    }
    portEXIT_CRITICAL(&s_audio_mux);
    if (!playing) {
        if (s_external_barge_in_cb != NULL) {
            return s_external_barge_in_cb();
        }
        return false;
    }
    set_playing_state(false);
    if (streaming) {
        uint8_t *hdr = heap_caps_malloc(AUDIO_HEADER_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        uint8_t *tag = heap_caps_malloc(AUDIO_HMAC_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (hdr != NULL && tag != NULL) {
            (void)send_signed_event(&peer, AUDIO_TYPE_BARGE_IN, next_tx_ctrl_seq(), hdr, tag);
        }
        heap_caps_free(hdr);
        heap_caps_free(tag);
    }
    ESP_LOGI(TAG, "已触发播报打断（BargeIn）");
    return true;
}

esp_err_t host_audio_start(uint16_t port)
{
    if (s_socket >= 0) {
        return ESP_OK;
    }
    esp_err_t err = bsp_audio_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "板载音频初始化失败: %s", esp_err_to_name(err));
        return err;
    }
    s_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_socket < 0) {
        return ESP_FAIL;
    }
    int receive_buffer = 8192;
    (void)setsockopt(s_socket, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer));
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(s_socket, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(s_socket);
        s_socket = -1;
        return ESP_FAIL;
    }
    ESP_LOGI(TAG, "Opus UDP 音频监听端口 %u（16 kHz 原生 + 板端 VAD + 本地 wake_man）",
             (unsigned)port);
    TaskHandle_t rx_task = NULL;
    TaskHandle_t tx_task = NULL;
    BaseType_t rx_ok = xTaskCreatePinnedToCoreWithCaps(playback_task, "audio_rx", AUDIO_RX_STACK_BYTES,
        NULL, AUDIO_TASK_PRIO, &rx_task, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    BaseType_t tx_ok = xTaskCreatePinnedToCoreWithCaps(microphone_task, "audio_tx", AUDIO_TX_STACK_BYTES,
        NULL, AUDIO_TASK_PRIO, &tx_task, 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return rx_ok == pdPASS && tx_ok == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

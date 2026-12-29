#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool     enabled;
    bool     running;
    bool     sr_ready;
    bool     awake;
    char     state[16];
    char     message[196];
    char     last_transcript[160];
    char     last_reply[196];
    uint32_t turns;
} voice_runtime_status_t;

/** 在 Wi-Fi/BLE 启动前预加载 ESP-SR 模型与 FST（此时内部 RAM 充裕，避免建图峰值抖动）。 */
esp_err_t voice_engine_preload(void);

/** 启动板端独立语音引擎后台任务（ESP-SR AFE + MultiNet7 本地唤醒 + DeepSeek ASR/Chat + 可选 HTTP TTS）。 */
esp_err_t voice_engine_start(void);

/** 配置变更后热重载（由 /api/voice/config POST 调用）。 */
void voice_engine_reload_config(void);

/** 清空多轮对话历史。 */
void voice_engine_clear_history(void);

/** 触发一次本地 wake_man.wav 试播。 */
bool voice_engine_test_wake(void);

/** 异步播报一段中文短句（用于云推送提醒；不开启语音对话窗口，不影响当前会话）。 */
bool voice_engine_speak_async(const char *text);

/** 读取运行态快照（供 /api/voice/config 与 /api/state 返回）。 */
void voice_engine_get_status(voice_runtime_status_t *out);

#ifdef __cplusplus
}
#endif

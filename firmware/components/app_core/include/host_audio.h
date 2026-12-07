#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HOST_AUDIO_DEFAULT_PORT 6000

esp_err_t host_audio_start(uint16_t port);

/** 触发播报打断（停播并向已鉴权上位机发送 EAV1 BargeIn 控制包）；当前未在播报时委托独立语音回调。 */
bool host_audio_trigger_barge_in(void);

/** 当前是否处于上位机 EAV1 音频会话中（独立语音引擎据此自动让出 I2S）。 */
bool host_audio_is_streaming(void);

/** 本地 0 延迟播放内置/SD 卡 wake_man.wav（供板端独立语音复用）。 */
bool host_audio_play_local_wake(void);

/** 本地 0 延迟播放内置/SD 卡 mamba_out.wav（说“再见”离线/在线告别回应）。 */
bool host_audio_play_local_exit(void);

/** 注册独立语音引擎的按键打断回调。 */
void host_audio_register_barge_in_cb(bool (*cb)(void));

#ifdef __cplusplus
}
#endif

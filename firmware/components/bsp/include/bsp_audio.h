#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BSP_AUDIO_SAMPLE_RATE 16000

esp_err_t bsp_audio_init(void);
int bsp_audio_read(int16_t *samples, int max_samples);
int bsp_audio_write(const int16_t *samples, int sample_count);
void bsp_audio_set_playing(bool playing);
void bsp_audio_set_volume(int volume);

#ifdef __cplusplus
}
#endif

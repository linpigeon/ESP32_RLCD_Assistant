#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t at_ms;
    char text[80];
} boot_trace_event_t;

void boot_trace_reset(void);
void boot_trace_log(const char *stage, const char *result);
size_t boot_trace_count(void);
const boot_trace_event_t *boot_trace_get(size_t index);
uint32_t boot_trace_elapsed_ms(void);

#ifdef __cplusplus
}
#endif

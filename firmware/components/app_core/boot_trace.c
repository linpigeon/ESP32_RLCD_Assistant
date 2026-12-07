#include "boot_trace.h"

#include <stdio.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"

#define BOOT_TRACE_MAX_EVENTS 40

static const char *TAG = "boot";

extern void ui_boot_progress_refresh(void) __attribute__((weak));

static EXT_RAM_BSS_ATTR boot_trace_event_t s_events[BOOT_TRACE_MAX_EVENTS];
static size_t s_count;
static int64_t s_start_us;

void boot_trace_reset(void)
{
    s_start_us = esp_timer_get_time();
    s_count = 0;
}

void boot_trace_log(const char *stage, const char *result)
{
    if (s_count >= BOOT_TRACE_MAX_EVENTS) {
        return;
    }
    boot_trace_event_t *ev = &s_events[s_count++];
    ev->at_ms = boot_trace_elapsed_ms();
    (void)snprintf(ev->text, sizeof(ev->text), "%s  %s",
                   stage ? stage : "", result ? result : "");
    ESP_LOGI(TAG, "%u.%03us  %s", (unsigned)(ev->at_ms / 1000),
             (unsigned)(ev->at_ms % 1000), ev->text);
    if (ui_boot_progress_refresh != NULL) {
        ui_boot_progress_refresh();
    }
}

size_t boot_trace_count(void)
{
    return s_count;
}

const boot_trace_event_t *boot_trace_get(size_t index)
{
    return index < s_count ? &s_events[index] : NULL;
}

uint32_t boot_trace_elapsed_ms(void)
{
    if (s_start_us == 0) {
        return 0;
    }
    return (uint32_t)((esp_timer_get_time() - s_start_us) / 1000);
}

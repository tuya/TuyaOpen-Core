#pragma once

#include <stdint.h>

/* Round finite waits up, reserving portMAX_DELAY for the explicit forever sentinel. */
static inline TickType_t port_wait_ticks(uint32_t timeout_ms)
{
    if (timeout_ms == UINT32_MAX) {
        return portMAX_DELAY;
    }
    uint64_t ticks = ((uint64_t)timeout_ms * configTICK_RATE_HZ + 999U) / 1000U;
    return ticks >= portMAX_DELAY ? portMAX_DELAY - 1 : (TickType_t)ticks;
}

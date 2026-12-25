// Exercise the ESP-IDF conversion on the host without emulating the scheduler.
#include <assert.h>
#include <stdint.h>

typedef uint32_t TickType_t;
#define portMAX_DELAY UINT32_MAX
#include "../../port/esp-idf/src/port_wait_ticks.h"

int main(void)
{
    assert(port_wait_ticks(0) == 0);
    assert(port_wait_ticks(1) == 1);
    assert(port_wait_ticks(999) == (configTICK_RATE_HZ == 100 ? 100 : 999));
    assert(port_wait_ticks(1000) == configTICK_RATE_HZ);
    assert(port_wait_ticks(1001) == configTICK_RATE_HZ + 1);
    assert(port_wait_ticks(UINT32_MAX - 1) == (configTICK_RATE_HZ == 100 ? 429496730U : UINT32_MAX - 1));
    assert(port_wait_ticks(UINT32_MAX) == portMAX_DELAY);
    return 0;
}

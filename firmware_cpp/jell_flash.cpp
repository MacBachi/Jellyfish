#include "jell_flash.hpp"

#include "pico/stdlib.h"
#include "pico/flash.h"
#include "hardware/watchdog.h"
#include "jell_state.hpp"

int JellFlash::safe_execute(void (*fn)(void*), void* param, unsigned timeout_ms)
{
    g_core1_park = true;
    const uint64_t start = time_us_64();
    while (!g_core1_parked && time_us_64() - start < 200000)
        tight_loop_contents();
    const int rc = flash_safe_execute(fn, param, timeout_ms);
    g_core1_park = false;
    watchdog_update();
    return rc;
}

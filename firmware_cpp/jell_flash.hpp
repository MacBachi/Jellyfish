#pragma once
// Flash writes from core 0 while core 1 drives the LEDs. flash_safe_execute pauses core 1 in
// RAM and turns interrupts off for the write; on top of that core 1 is first asked to park
// between two frames, so the pause never lands in the middle of an LED push (a cut push
// leaves the ring half updated, see jell_led.hpp).
namespace JellFlash
{
    // Runs fn(param) with core 1 parked and locked out and interrupts off; feeds the watchdog
    // afterwards. Returns the flash_safe_execute result (PICO_OK on success).
    int safe_execute(void (*fn)(void*), void* param, unsigned timeout_ms = 2000);
}

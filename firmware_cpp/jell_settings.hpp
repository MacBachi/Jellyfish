#pragma once
// The bloom's look, remembered across restarts: mode, brightness, hue, cycle, filament
// switch and sound sensitivity, plus this jelly's own microphone trim and its tentacles. Every jelly keeps a
// copy of the last look it showed (its own commands or the AP's STATE), so a jelly that
// restarts and ends up as the AP brings the look back instead of the defaults.
//
// Lives in the last flash sector (the SDK leaves it free; the linker keeps the program out
// of the last four, see CMakeLists.txt). Writes are rare: only after the values have stopped
// changing for SETTINGS_SETTLE_MS, at most once per SETTINGS_MIN_INTERVAL_MS, and only when
// something differs from what is stored. Core 1 parks between two frames for the write so
// the flash lockout never interrupts an LED push.
#include "jell_state.hpp"

namespace Settings
{
    // What belongs to this one jelly and never travels in STATE.
    struct Local
    {
        float trim;          // microphone trim
        int tentacles;       // tentacles fitted, for the current estimate
        int tentacle_leds;   // LEDs on each of them
    };

    // Restore the look and this jelly's own values from flash. Returns true when a valid
    // record was found; fields without a valid stored value keep what they held.
    bool load(JellState& state, Local& local);

    // The look changed (own command or applied STATE): remember it, written later by poll().
    void note(const JellState& state);

    // This jelly's microphone trim changed.
    void note_trim(float trim);

    // This jelly's tentacles changed.
    void note_tentacles(int tentacles, int tentacle_leds);

    // Core 0, from the main loop: writes a pending change once it has settled.
    void poll();
}

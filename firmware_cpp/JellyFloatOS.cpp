#include <cstdio>
#include <cstdlib>
#include "pico/stdlib.h"
#include "pico/multicore.h"
#include "hardware/watchdog.h"
#include <cmath>
#include <algorithm>

#include "jell_led.hpp"
#include "jell_audio.hpp"
#include "jell_canvas.hpp"
#include "jell_config.hpp"
#include "jell_effects.hpp"
#include "jell_state.hpp"
#include "jell_settings.hpp"
#include "jell_ota.hpp"
#include "jell_beat.hpp"
#include "jell_net.hpp"
#include "jell_findmy.hpp"

namespace {
    constexpr uint BUTTON_PREV = 19;
    constexpr uint BUTTON_NEXT = 20;
    constexpr uint LOOP_SLEEP_DURATION_MS = 20;
}

// Shared between the cores, see jell_state.hpp. Core 0 (jell_net) writes, core 1 reads.
SharedState g_state;
volatile uint32_t g_local_beat_count = 0;
volatile uint32_t g_core1_frames = 0;
volatile bool g_core1_park = false;
volatile bool g_core1_parked = false;
volatile float g_trim = JellConfig::DEFAULT_TRIM;
volatile int g_tentacles = JellConfig::DEFAULT_TENTACLES;        // fitted, for the current estimate
volatile int g_tentacle_leds = JellConfig::DEFAULT_TENTACLE_LEDS;
volatile float g_local_level = 0.0f;
// The filter bank, for the apps' virtual jellies: they render the same sound-reactive modes.
volatile float g_local_bass = 0.0f;
volatile float g_local_mid = 0.0f;
volatile float g_local_treble = 0.0f;
volatile float g_local_melody = 0.0f;
volatile float g_local_rise = 0.0f;
volatile float g_local_quiet = 0.0f;
volatile float g_local_phase = 0.0f;
volatile float g_local_conf = 0.0f;
volatile float g_local_tempo_period_s = 0.0f;
volatile float g_local_floor = 0.0f;
volatile float g_local_ceiling = 0.0f;

// --- Global State ---
// Initialize LEDs     
LedString ring(pio0, 1, 2, JellConfig::NUMBER_LEDS_IN_RING, JellConfig::LED_ORDER_RING);
// One LedString per tentacle header NeoPix2..NeoPix8 (GPIO 3..9).
// PIO0 SM0 belongs to the microphone. PIO1 SM2/SM3 and PIO2 SM3 stay unclaimed so the
// CYW43 WLAN driver can pick one of them.
LedString spokes[JellConfig::NUMBER_OF_TENTACLES] = {
    LedString(pio0, 2, 3, JellConfig::NUMBER_LEDS_IN_EACH_TENTACLE, JellConfig::LED_ORDER_TENTACLE),
    LedString(pio0, 3, 4, JellConfig::NUMBER_LEDS_IN_EACH_TENTACLE, JellConfig::LED_ORDER_TENTACLE),
    LedString(pio1, 0, 5, JellConfig::NUMBER_LEDS_IN_EACH_TENTACLE, JellConfig::LED_ORDER_TENTACLE),
    LedString(pio1, 1, 6, JellConfig::NUMBER_LEDS_IN_EACH_TENTACLE, JellConfig::LED_ORDER_TENTACLE),
    LedString(pio2, 0, 7, JellConfig::NUMBER_LEDS_IN_EACH_TENTACLE, JellConfig::LED_ORDER_TENTACLE),
    LedString(pio2, 1, 8, JellConfig::NUMBER_LEDS_IN_EACH_TENTACLE, JellConfig::LED_ORDER_TENTACLE),
    LedString(pio2, 2, 9, JellConfig::NUMBER_LEDS_IN_EACH_TENTACLE, JellConfig::LED_ORDER_TENTACLE)
};

PwmLight noodles[JellConfig::NUMBER_OF_NOODLES] = {
    PwmLight(12, 0.5f, 0.0f, 0.8f),
    PwmLight(13, 0.0f, 0.5f, 0.8f),
    PwmLight(14, -0.5f, 0.0f, 0.8f),
    PwmLight(15, 0.0f, -0.5f, 0.8f)
};

// Initialize Audio on PIO0, state machine 0, BCLK=Pin16, WS = BCLK + 1, DIN=Pin18
Microphone mic(256);

Canvas canvas(ring, spokes, noodles);

// Identify: the AP jelly blinks red, every other jelly blue, IDENT_BLINKS times in step
// with each other (the blink phase comes from the shared master time). Returns true
// while it is drawing, in which case the normal effect is skipped for this frame.
bool render_ident(const JellState& s, int64_t master_us)
{
    if (s.ident_start_master_us == 0)
        return false;

    const int64_t period_us = (int64_t)(JellConfig::IDENT_BLINK_PERIOD_S * 1e6f);
    const int64_t elapsed_us = master_us - s.ident_start_master_us;

    if (elapsed_us < 0 || elapsed_us >= period_us * JellConfig::IDENT_BLINKS)
        return false;

    const bool on = (elapsed_us % period_us) < period_us / 2;

    // True red / blue regardless of the current hue offset, and bounded: see IDENT_BRIGHTNESS.
    canvas.set_global(std::max(s.brightness, JellConfig::IDENT_BRIGHTNESS), 0.0f);
    canvas.all_pixels_hsv(s.is_ap ? 0.0f : 240.0f, 1.0f, on ? 1.0f : 0.0f);
    canvas.all_noodles_level(on ? 1.0f : 0.0f);
    return true;
}

// Draw one frame of `mode` into the canvas. Nothing is sent to the LEDs here.
void render_mode(JellConfig::DisplayMode mode, const JellState& s, const AudioFrame& audio, float time, bool beat)
{
    switch (mode)
    {
    case JellConfig::DisplayMode::micLevelCheck:
    {
        // Every 16th frame, about 9 a second: one line per frame (~140/s) filled the USB
        // serial faster than a terminal reads it, and core 1 then waits in printf.
        static uint32_t level_lines = 0;
        if ((level_lines++ & 15u) == 0)
            printf(">Level: %f, RMS: %f, RMS_Min: %f, RMS_Max: %f, smoothed_peak: %f, smoothed_level: %f\n",
                   audio.level, audio.rms, audio.rms_min, audio.rms_max, audio.smoothed_peak, audio.smoothed_level);
        effect_miclevelCheck(canvas, audio);
        break;
    }

    case JellConfig::DisplayMode::LEDChannelTest:
        effect_LEDchanneltest(canvas);
        break;

    case JellConfig::DisplayMode::Mic_NField:
        effect_micNField(canvas, audio, time);
        break;

    case JellConfig::DisplayMode::Mic_Drops:
        effect_micDrops(canvas, audio, time, beat);
        break;

    case JellConfig::DisplayMode::Sundown:
        effect_sundown(canvas, audio, time);
        break;

    case JellConfig::DisplayMode::Tide:
        effect_tide(canvas, audio, time);
        break;

    case JellConfig::DisplayMode::Pulse:
        effect_pulse(canvas, audio, time);
        break;

    case JellConfig::DisplayMode::Rise:
        effect_rise(canvas, audio, time);
        break;

    case JellConfig::DisplayMode::Voice:
        effect_voice(canvas, audio, time);
        break;

    case JellConfig::DisplayMode::Relay:
        effect_relay(canvas, audio, time, s.slot, s.beat_count, 1);
        break;

    case JellConfig::DisplayMode::Relay_Bar:
        effect_relay(canvas, audio, time, s.slot, s.beat_count, 4);
        break;

    case JellConfig::DisplayMode::Palette:
        effect_palette(canvas, time, palette_hue(s.slot, time, s.cycle_period_s, false));
        break;

    case JellConfig::DisplayMode::Palette_Cycle:
        effect_palette(canvas, time, palette_hue(s.slot, time, s.cycle_period_s, true));
        break;

    case JellConfig::DisplayMode::Ambient_Rainbow:
        effect_ambientNField(canvas, time, 1.0f, 220.0f, 360.0f, 0.15f);
        break;

    case JellConfig::DisplayMode::Ambient_Deepsea:
        effect_ambientNField(canvas, time, 2.0f, 220.0f, 100.0f, 0.8f);
        break;

    case JellConfig::DisplayMode::Breathe:
        effect_breathe(canvas, time);
        break;

    case JellConfig::DisplayMode::Glimmer:
        effect_glimmer(canvas);
        break;

    case JellConfig::DisplayMode::Aurora:
        effect_aurora(canvas, time);
        break;

    case JellConfig::DisplayMode::Current:
        effect_current(canvas, time);
        break;

    case JellConfig::DisplayMode::Lantern:
        effect_lantern(canvas, time);
        break;

    case JellConfig::DisplayMode::Moonlight:
        effect_moonlight(canvas, time);
        break;

    case JellConfig::DisplayMode::Drizzle:
        effect_drizzle(canvas);
        break;

    case JellConfig::DisplayMode::Fireflies:
        effect_fireflies(canvas);
        break;

    case JellConfig::DisplayMode::Swarm:
        effect_swarm(canvas, time, s.slot);
        break;

    case JellConfig::DisplayMode::Whisper:
        effect_whisper(canvas, audio, time);
        break;

    case JellConfig::DisplayMode::SOS:
        effect_sos(canvas, time);
        break;

    default:
        // Playlist itself never gets here (effective_mode resolves it); hold black.
        canvas.clear();
        break;
    }
}


// --- Main ---

// This runs ONLY on Core 1
[[noreturn]] void core1_entry()
{
    FindMy::core1_init(); // core 0 may pause this core to write flash

    static BeatDetector beat_detector;
    static uint32_t seen_network_beats = 0;

    // Crossfade bookkeeping: which mode is on the LEDs and how far the blend from the
    // previous picture has come. The timer runs on the local clock; master time can slew.
    JellConfig::DisplayMode shown = JellConfig::DisplayMode::Count; // nothing shown yet
    bool fading = false;
    uint64_t fade_start_us = 0;
    float mix = 1.0f;
    int64_t last_anim_us = -1;

    while (true)
    {
        // Core 0 writes flash now and then; wait here, between frames, so the lockout never
        // lands in the middle of an LED push.
        if (g_core1_park)
        {
            g_core1_parked = true;
            while (g_core1_park)
                tight_loop_contents();
            g_core1_parked = false;
        }

        const JellState s = g_state.read();
        canvas.set_fitted(g_tentacles, g_tentacle_leds);

        // Every mode captures audio: it keeps the adaptive range calibrated and paces the
        // loop at the microphone's buffer rate. The DMA fills while we render.
        AudioFrame audio = mic.capture(s.sensitivity * g_trim);
        g_local_level = audio.smoothed_level;
        g_local_bass = audio.bass;
        g_local_mid = audio.mid;
        g_local_treble = audio.treble;
        g_local_melody = audio.melody;
        g_local_rise = audio.rise;
        g_local_quiet = audio.quiet;
        g_local_phase = audio.tempo_phase;
        g_local_conf = audio.tempo_conf;
        g_local_tempo_period_s = audio.tempo_bpm > 1.0f ? 60.0f / audio.tempo_bpm : 0.0f;
        g_local_floor = audio.rms_min;
        g_local_ceiling = audio.rms_max;

        // Master time: the AP's clock, which every station follows via time_offset_us.
        const int64_t master_us = (int64_t)time_us_64() + s.time_offset_us;
        int64_t anim_us = master_us % JellConfig::ANIMATION_WRAP_US;
        if (anim_us < 0) anim_us += JellConfig::ANIMATION_WRAP_US;
        const float time = (float)anim_us * 1e-6f;
        // A clock that went back by more than a few seconds wrapped (or the AP changed and
        // master time jumped): blend over the jump like a mode change.
        const bool clock_jumped = last_anim_us >= 0 && anim_us + 5000000 < last_anim_us;
        last_anim_us = anim_us;

        // The bloom's tempo, when the AP has told us one: its phase runs on master time, so
        // every jelly breathes together, and a jelly that just joined is in step at once.
        // After the AP goes quiet the confidence fades and our own tracker takes over.
        if (s.tempo_period_us != 0)
        {
            const int64_t period = (int64_t)s.tempo_period_us;
            int64_t into = (master_us - s.tempo_anchor_master_us) % period;
            if (into < 0) into += period;
            const float age_s = (float)(time_us_64() - s.tempo_rx_local_us) * 1e-6f;
            const float fade = age_s < JellConfig::TEMPO_HOLD_S
                ? 1.0f : expf(-(age_s - JellConfig::TEMPO_HOLD_S) / JellConfig::TEMPO_FADE_TAU_S);
            const float net_conf = s.tempo_conf * fade;
            if (net_conf > audio.tempo_conf)
            {
                audio.tempo_phase = (float)into / (float)period;
                audio.tempo_bpm = 6e7f / (float)period;
                audio.tempo_conf = net_conf;
            }
        }

        const JellConfig::DisplayMode mode = effective_mode(s, master_us); // jell_state.hpp

        if (render_ident(s, master_us))
        {
            canvas.show();
            g_core1_frames = g_core1_frames + 1;
            shown = mode; // no crossfade out of the blink
            fading = false;
            mix = 1.0f;
            continue;
        }

        if ((mode != shown || clock_jumped) && shown != JellConfig::DisplayMode::Count)
        {
            canvas.begin_crossfade(fading ? mix : 1.0f);
            fading = true;
            fade_start_us = time_us_64();
            mix = 0.0f;
        }
        if (mode != shown)
        {
            if (mode == JellConfig::DisplayMode::Mic_Drops)
                seen_network_beats = s.beat_count; // don't fire a stale beat on entry
            shown = mode;
        }

        if (fading)
        {
            const float t = (float)(time_us_64() - fade_start_us) * 1e-6f / JellConfig::CROSSFADE_S;
            if (t >= 1.0f)
            {
                fading = false;
                mix = 1.0f;
            }
            else
            {
                mix = t * t * (3.0f - 2.0f * t);
            }
        }

        canvas.set_global(s.brightness, s.hue_offset, s.noodle_follow);

        // Drops and Relay both live off the bloom's shared beat; the AP is the ear.
        const bool wants_beats = mode == JellConfig::DisplayMode::Mic_Drops
                              || mode == JellConfig::DisplayMode::Relay
                              || mode == JellConfig::DisplayMode::Relay_Bar;
        bool beat = false;
        if (wants_beats)
        {
            if (s.follow_network_beats)
            {
                // Station: drop whenever the AP told us it heard a beat.
                beat = (s.beat_count != seen_network_beats);
                seen_network_beats = s.beat_count;
            }
            else
            {
                // AP or lone jelly: listen ourselves, and let core 0 tell the others.
                beat = beat_detector.update(audio.level);
                if (beat)
                    g_local_beat_count = g_local_beat_count + 1;
            }
        }

        render_mode(mode, s, audio, time, beat);
        canvas.show(mix);
        g_core1_frames = g_core1_frames + 1;
    }
}


[[noreturn]] int main()
{
    // Why did we start? A watchdog reboot leaves its reason in scratch[0] (see the loop below).
    const bool watchdog_rebooted = watchdog_enable_caused_reboot();
    const uint32_t watchdog_reason = watchdog_hw->scratch[0];
    watchdog_hw->scratch[0] = 0;

    stdio_init_all();
    sleep_ms(1000);
    if (watchdog_rebooted)
        printf("watchdog reboot, reason 0x%08lx\n", (unsigned long)watchdog_reason);

    mic.init(
        pio0,
        0,
        16,
        18);

    gpio_init(BUTTON_PREV);
    gpio_set_dir(BUTTON_PREV, GPIO_IN);
    gpio_pull_up(BUTTON_PREV);

    gpio_init(BUTTON_NEXT);
    gpio_set_dir(BUTTON_NEXT, GPIO_IN);
    gpio_pull_up(BUTTON_NEXT);

    // Map LEDs to 3D/Spatial coordinates
    // Map LEDs around a unit circle
    for (int i = 0; i < JellConfig::NUMBER_LEDS_IN_RING; i++)
    {
        float angle = 2.0f * M_PI * (float)i / (float)JellConfig::NUMBER_LEDS_IN_RING;

        float x = cosf(angle);
        float y = sinf(angle);

        ring.map_pixel(i, x, y, 0.0f);
    }

    // Height of each tentacle LED below the ring. The first 12 values were measured on the
    // draped tentacles; beyond that the tentacle is assumed to hang straight down.
    constexpr float height_map[] = {
        -1, -2, -2.75, -1.75, -0.5, -0.5, -1.5, -2.5, -3.5, -4.5, -5.5, -6.5,
        -7.5, -8.5, -9.5, -10.5};
    static_assert(sizeof(height_map) / sizeof(height_map[0]) == JellConfig::NUMBER_LEDS_IN_EACH_TENTACLE,
                  "height_map needs one entry per tentacle LED");

    // Where each tentacle hangs on the unit circle of the ring. NeoPix2..5 sit on the four
    // ribs of the print, NeoPix6..8 in between them.
    constexpr float tentacle_xy[][2] = {
        {1.0f, 0.0f}, {0.0f, 1.0f}, {-1.0f, 0.0f}, {0.0f, -1.0f},
        {0.7071f, 0.7071f}, {-0.7071f, 0.7071f}, {-0.7071f, -0.7071f}};
    static_assert(sizeof(tentacle_xy) / sizeof(tentacle_xy[0]) == JellConfig::NUMBER_OF_TENTACLES,
                  "tentacle_xy needs one entry per tentacle");

    for (int s = 0; s < JellConfig::NUMBER_OF_TENTACLES; s++)
    {
        for (int i = 0; i < JellConfig::NUMBER_LEDS_IN_EACH_TENTACLE; i++)
        {
            spokes[s].map_pixel(i, tentacle_xy[s][0], tentacle_xy[s][1], height_map[i]);
        }
    }

    g_state.write(JellState{});
    multicore_launch_core1(core1_entry);

    // Radio and role election; the LEDs are already running on core 1 by now.
    OTA::init();    // which partition we run from, and whether this boot is on trial
    Net::init();
    FindMy::init(); // needs the radio: BLE advertising if a key is stored

    bool last_prev = false;
    bool last_next = false;

    // From here on the watchdog runs. Everything slow (radio bring-up, BTstack) is done;
    // nothing in the loop blocks for seconds. Core 1 must keep rendering for the feed.
    uint32_t fed_frames = g_core1_frames;
    uint64_t frames_moved_us = time_us_64();
    bool core1_stalled = false;
    watchdog_enable(JellConfig::WATCHDOG_TIMEOUT_MS, true);

    while (true)
    {
        const bool prev = !gpio_get(BUTTON_PREV);
        const bool next = !gpio_get(BUTTON_NEXT);

        // Buttons act on every jelly: the new mode is announced to the network.
        if (prev && !last_prev)
        {
            Net::handle_line("PREV", true);
        }

        if (next && !last_next)
        {
            Net::handle_line("NEXT", true);
        }

        // Either button shortly after power-up is the physical trigger for Find My setup.
        if ((prev && !last_prev) || (next && !last_next))
            FindMy::button_pressed();

        last_prev = prev;
        last_next = next;

        Net::poll();
        FindMy::poll();
        Settings::poll();
        OTA::poll();

        // Feed the watchdog only while core 1 still produces frames. A stalled core 1 is
        // logged once, then the watchdog is left to bite.
        const uint32_t frames = g_core1_frames;
        const uint64_t now_us = time_us_64();
        if (frames != fed_frames)
        {
            fed_frames = frames;
            frames_moved_us = now_us;
        }
        if (now_us - frames_moved_us < (uint64_t)JellConfig::WATCHDOG_CORE1_STALL_MS * 1000)
        {
            watchdog_update();
        }
        else if (!core1_stalled)
        {
            core1_stalled = true;
            watchdog_hw->scratch[0] = JellConfig::WATCHDOG_REASON_CORE1;
            printf("core 1 stopped rendering, letting the watchdog restart us\n");
        }

        sleep_ms(LOOP_SLEEP_DURATION_MS);
    }
}

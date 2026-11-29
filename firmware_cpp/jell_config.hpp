#ifndef JELLYOS_JELLCONFIG_HPP
#define JELLYOS_JELLCONFIG_HPP

#include "jell_led.hpp" // ColourOrder

class JellConfig {

public:

    // Order defines the MODE numbers on the network and the button cycle, so every jelly
    // in a bloom must run the same firmware version. The calm modes come first, the two
    // test modes last.
    enum class DisplayMode
    {
        Breathe,
        Glimmer,
        Aurora,
        Current,
        Lantern,
        Moonlight,
        Drizzle,
        Fireflies,
        Swarm,
        Whisper,
        Playlist,
        Mic_NField,
        Mic_Drops,
        Sundown,
        Tide,
        Pulse,
        Rise,
        Voice,
        Relay,
        Palette,
        Palette_Cycle,
        Ambient_Rainbow,
        Ambient_Deepsea,
        micLevelCheck,
        LEDChannelTest,
        SOS,
        Relay_Bar,      // Relay one bar at a time: the pulse moves on every fourth beat

        Count
    };

    // Playlist: cycles through these modes, one every PLAYLIST_STEP_S seconds, chosen from
    // the shared master time so every jelly switches at the same moment.
    static constexpr float PLAYLIST_STEP_S = 180.0f;
    static constexpr DisplayMode PLAYLIST[] = {
        DisplayMode::Breathe, DisplayMode::Glimmer, DisplayMode::Aurora, DisplayMode::Current,
        DisplayMode::Lantern, DisplayMode::Moonlight, DisplayMode::Drizzle, DisplayMode::Fireflies,
        DisplayMode::Swarm, DisplayMode::Palette_Cycle};
    static constexpr int PLAYLIST_SIZE = sizeof(PLAYLIST) / sizeof(PLAYLIST[0]);

    static constexpr bool playlist_is_valid()
    {
        for (int i = 0; i < PLAYLIST_SIZE; i++)
            if (PLAYLIST[i] == DisplayMode::Playlist || PLAYLIST[i] == DisplayMode::Count)
                return false;
        return true;
    }

    // Every mode change blends the previous picture into the new one over this long.
    static constexpr float CROSSFADE_S = 1.0f;

    // The effects get the animation clock as float seconds. A float of the AP's uptime loses
    // precision (15 ms steps after 36 h, 125 ms after 12 days: fast flicker turns to stairs),
    // so the clock wraps every 2^14 s, about 4.5 h, where a float still resolves 1 ms. It is
    // master time, so every jelly wraps at the same moment, behind a crossfade. The app's
    // engine wraps the same way (JellyEngine.animationWrapUs).
    static constexpr int64_t ANIMATION_WRAP_US = 16384LL * 1000000LL;

    // LEDs in the ring. Also sets the angular spacing of the ring's pixels, so it must match
    // the strip actually fitted. Overridable per build like the network settings below, e.g.
    //   cmake ... -DJELL_RING_LEDS=39
#ifndef JELL_RING_LEDS
#define JELL_RING_LEDS 96
#endif
    static constexpr int NUMBER_LEDS_IN_RING = JELL_RING_LEDS;

    // Tentacles hang off the NeoPix2..NeoPix8 headers of the jellyboard (GPIO 3..9).
    // The firmware always drives all of them; a header without a strip simply sends into nothing.
    static constexpr int NUMBER_OF_TENTACLES = 7;

    // Deliberate upper bound for the tentacle length. A shorter strip ignores the surplus
    // data, a longer strip stays dark beyond this count, so raise it before building longer
    // tentacles. Keep it modest: every configured LED costs ~30 us of output time per frame,
    // whether or not it physically exists.
    static constexpr int NUMBER_LEDS_IN_EACH_TENTACLE = 16;

    // PWM "noodle" LEDs on the LED1..LED4 headers (GPIO 12..15), fixed by the board.
    static constexpr int NUMBER_OF_NOODLES = 4;

    // Byte order of the fitted strips (RGB, RBG, GRB, GBR, BRG, BGR). Check with the LED
    // channel test: it must show red, then green, then blue. Overridable per build, e.g.
    //   cmake ... -DJELL_RING_ORDER=RBG -DJELL_TENTACLE_ORDER=GRB
#ifndef JELL_RING_ORDER
#define JELL_RING_ORDER RGB
#endif
#ifndef JELL_TENTACLE_ORDER
#define JELL_TENTACLE_ORDER RGB
#endif
    static constexpr auto LED_ORDER_RING = ColourOrder::JELL_RING_ORDER;

    static constexpr auto LED_ORDER_TENTACLE = ColourOrder::JELL_TENTACLE_ORDER;

    // Compile-time cap on the overall brightness, multiplied into every pixel and noodle.
    static constexpr float BRIGHTNESS_MODIFIER = 1.0f;

    // Current limit for the whole jelly, in mA. All the LED current goes through the
    // micro-USB socket and one 0.4 mm trace (README "Power"), and the bright modes at full
    // brightness draw 2 to 4 A, enough to drop the rail and reset the jelly. Every frame the
    // firmware estimates its current from the colours it is about to send and, above the
    // limit, scales the whole frame down evenly. It is an estimate, not a measurement: the
    // board has no current sensor. The figures below are the cautious ones (WS2812B at
    // 60 mA full white, the tentacles' WS2812B-4040 at 48 mA). The ring counts whole; of the
    // tentacles only the fitted ones count (DEFAULT_TENTACLES below, set per jelly with
    // TENTACLES), so a jelly with more strips than it was told about can exceed the limit.
    // 0 turns the limit off, for jellies whose LEDs are fed straight from the supply:
    //   cmake ... -DJELL_CURRENT_LIMIT_MA=0
#ifndef JELL_CURRENT_LIMIT_MA
#define JELL_CURRENT_LIMIT_MA 1500
#endif
    static constexpr float CURRENT_LIMIT_MA = JELL_CURRENT_LIMIT_MA;
    static constexpr float RING_CHANNEL_MA = 19.7f;     // one colour channel of a ring LED at full
    static constexpr float TENTACLE_CHANNEL_MA = 15.7f; // one colour channel of a tentacle LED at full
    static constexpr float LED_DARK_MA = 1.0f;          // every LED, even when dark
    static constexpr float BOARD_MA = 80.0f;            // the Pico 2 W with WLAN up
    static constexpr float NOODLE_MA = 10.0f;           // one noodle at full level

    // The tentacles a jelly has, for the current estimate, until it is told otherwise with
    // "TENTACLES <id> <count> <leds>" (web page, kept in its flash like the trim). The
    // original build hangs four tentacles of twelve LEDs.
    static constexpr int DEFAULT_TENTACLES = 4;
    static constexpr int DEFAULT_TENTACLE_LEDS = 12;
    static constexpr auto DEFAULT_DISPLAY_MODE = DisplayMode::Mic_NField;

    // Runtime defaults for the values that can later be changed over the network.
    // 20 %: bright enough for a room, and a jelly on USB power stays well inside what the
    // socket and the board carry (see README "Power"). BRIGHT raises it at runtime.
    static constexpr float DEFAULT_BRIGHTNESS = 0.2f;
    // Whether the brightness setting also dims the PWM noodles. Off by default: the noodles
    // are the jelly's bioluminescence and stay bright while the strips are turned down.
    static constexpr bool DEFAULT_NOODLE_FOLLOW = false;
    static constexpr float DEFAULT_HUE_OFFSET = 0.0f;

    // Palette modes: every jelly gets one of these hues (degrees) by its colour slot.
    // With more than PALETTE_SIZE jellies the palette wraps around.
    static constexpr int PALETTE_SIZE = 8;
    static constexpr float PALETTE[PALETTE_SIZE] = {0.0f, 30.0f, 60.0f, 120.0f, 180.0f, 220.0f, 270.0f, 310.0f};

    // Palette_Cycle: every jelly moves one palette step further every DEFAULT_CYCLE_PERIOD_S
    // seconds (changeable at runtime), blending over the last CYCLE_BLEND_S seconds of a period.
    static constexpr float DEFAULT_CYCLE_PERIOD_S = 10.0f;

    // --- Sound sensitivity ---
    // SENS is bloom-wide (like BRIGHT) and scales every microphone-driven value; TRIM is one
    // jelly's own correction on top, kept in that jelly's flash. Both multiply the level.
    static constexpr float DEFAULT_SENSITIVITY = 1.0f;
    static constexpr float SENS_MIN = 0.1f;
    static constexpr float SENS_MAX = 3.0f;
    static constexpr float DEFAULT_TRIM = 1.0f;
    static constexpr float TRIM_MIN = 0.25f;
    static constexpr float TRIM_MAX = 4.0f;

    // The overall level is measured against this jelly's own recent range: a floor that
    // follows the quiet moments and creeps up slowly, a ceiling that jumps to the loud ones
    // and decays slowly. Every jelly thus reads its own room the same way, however far
    // from the speaker it hangs. The ceiling never comes closer to the floor than the ratio
    // and the span below, so a silent room does not light up on its own noise (26000 raw
    // counts is the span the fixed clamps of 1.1.0 implied).
    static constexpr float LEVEL_FLOOR_FALL_TAU_S = 2.0f;
    static constexpr float LEVEL_FLOOR_RISE_TAU_S = 60.0f;
    static constexpr float LEVEL_CEIL_RISE_TAU_S = 0.3f;
    static constexpr float LEVEL_CEIL_FALL_TAU_S = 45.0f;
    static constexpr float LEVEL_MIN_RATIO = 2.0f;
    static constexpr float LEVEL_MIN_SPAN_COUNTS = 26000.0f;
    static constexpr float LEVEL_SETTLE_S = 1.0f;             // the microphone's switch-on thump is not calibration

    // The AP shares its tempo (TEMPO line: period, the master time of a beat, confidence).
    // A station keeps using it after the AP went quiet: fully for TEMPO_HOLD_S, then with
    // fading confidence, until its own tracker is the more confident one.
    static constexpr float TEMPO_HOLD_S = 2.0f;
    static constexpr float TEMPO_FADE_TAU_S = 8.0f;
    static constexpr float CYCLE_BLEND_S = 2.0f;

    // Identify: the AP jelly blinks red, all others blue, IDENT_BLINKS times in step.
    // Identify used to light every LED at full, whatever the brightness was set to, and a
    // 94-LED ring on one full channel pulls around 2 A through the micro-USB socket and the
    // board's single 0.4 mm trace (see README "Power"). That is enough to drop the rail and
    // reset the jelly. It now blinks at this level, or at the current brightness if that is
    // already higher; the blinking is what identifies a jelly, not the glare.
    static constexpr float IDENT_BRIGHTNESS = 0.30f;
    static constexpr float IDENT_BLINK_PERIOD_S = 0.5f;
    static constexpr int IDENT_BLINKS = 3;

    // --- Network ---
    // Every jelly runs the same firmware. On boot it looks for this network; if it finds
    // it, it joins as a station, otherwise it becomes the access point itself. Any device
    // that joins the network can control the bloom; there is no further authentication.
    //
    // Defaults can be overridden without editing this file, per build:
    //   cmake ... -DJELL_WIFI_SSID=bloom -DJELL_WIFI_PASSWORD=secret123
#ifndef JELL_WIFI_SSID
#define JELL_WIFI_SSID "\xF0\x9F\xAA\xBC" // the jellyfish emoji U+1FABC as UTF-8; an SSID is just bytes
#endif
#ifndef JELL_WIFI_PASSWORD
#define JELL_WIFI_PASSWORD "FroschUndMaus" // WPA2, at least 8 characters
#endif
    static constexpr const char* WIFI_SSID = JELL_WIFI_SSID;
    static constexpr const char* WIFI_PASSWORD = JELL_WIFI_PASSWORD;

    // Version. The VERSION file at the repository root is the single source for firmware
    // and app; CMake reads it and passes it in together with the git revision. Every
    // HELLO announces the version and the number of modes, so an app can show who runs
    // what and which modes a jelly knows. Nothing is refused on a mismatch.
#ifndef JELL_VERSION
#define JELL_VERSION "0.0.0"
#endif
#ifndef JELL_GIT_REV
#define JELL_GIT_REV "unknown"
#endif
    static constexpr const char* VERSION = JELL_VERSION;
    static constexpr const char* GIT_REV = JELL_GIT_REV;
#ifndef JELL_VARIANT
#define JELL_VARIANT "local"
#endif
    // Which build this is (default, ring39-GRB-tRGB, ring94-GRB-tRGB, ...): an update must
    // come from the same variant, see jell_ota.cpp and the app.
    static constexpr const char* VARIANT = JELL_VARIANT;

    // Over-the-air update: the flash holds the partition table (first 8 KB), two program
    // partitions A and B (firmware_cpp/ota/pt.json), and above them the four sectors the
    // firmware keeps its own data in (Find My, BTstack, settings). Physical flash offsets.
    static constexpr uint32_t OTA_PART_A_OFFSET = 8u * 1024;
    static constexpr uint32_t OTA_PART_SIZE = 1984u * 1024;
    static constexpr uint32_t OTA_PART_B_OFFSET = OTA_PART_A_OFFSET + OTA_PART_SIZE;

    static constexpr uint16_t NET_PORT = 4210;               // UDP, one text line per datagram

    // Election: a jelly that finds no network keeps listening for a random time in this
    // range, then listens through one more full scan, and only then becomes the AP.
    static constexpr uint32_t NET_ELECTION_MIN_MS = 10000;
    static constexpr uint32_t NET_ELECTION_MAX_MS = 120000;
    static constexpr uint32_t NET_JOIN_TIMEOUT_MS = 15000;   // give up joining and go back to the election
    static constexpr uint32_t NET_STATE_PERIOD_MS = 1000;    // AP: heartbeat with the full state
    static constexpr uint32_t NET_STATE_MIN_GAP_MS = 50;     // AP: throttle for state-after-change
    static constexpr uint32_t NET_HELLO_RETRY_MS = 5000;     // station: ask for a colour slot until it has one
    static constexpr uint32_t NET_HELLO_KEEPALIVE_MS = 10000; // station: say hello now and then, so the roster stays fresh
    static constexpr uint32_t NET_MEMBER_TIMEOUT_MS = 35000;  // AP: members not heard for this long are left out of roster replays
    static constexpr uint32_t NET_AP_SILENT_MS = 6000;
    // An AP keeps looking for a second jelly network every so often. Two jellies powered
    // while apart each become an AP, and without this they would never merge: the one
    // whose MAC compares lower steps down and joins the other.
    // 0 = never: measured 2026-09-13, an AP-mode scan does not report networks with our own
    // name (0 of 17..46 per scan), so the rival check cannot fire; the jittered rejoin wait
    // is what keeps two APs from forming. Set a period to re-enable the experiment.
    static constexpr uint32_t NET_AP_SCAN_PERIOD_MS = 0;
    // A station that loses its AP looks for it this long before it holds an election of
    // its own. An AP that merely restarted is back well within this, and a random election
    // in that window is how two jellies end up as two networks.
    static constexpr uint32_t NET_REJOIN_WAIT_MS = 60000;       // after a lost AP: look for it this long (plus jitter) before any election
    static constexpr uint32_t NET_REJOIN_JITTER_MS = 20000;     // random extra, so stations that lost the same AP do not become APs together
    static constexpr int NET_JOIN_MAX_FAILURES = 3;             // joins that fail in a row before the jelly gives up on that network for now
    static constexpr uint32_t NET_SCAN_STUCK_MS = 20000;        // scanning: a scan the chip never reports finished is abandoned after this
    static constexpr uint32_t NET_AP_CHECK_MS = 5000;           // AP: how often it checks its own interface
    static constexpr int NET_AP_SEND_FAIL_MAX = 10;             // AP: broadcasts failing in a row before the interface is restarted
    static constexpr int NET_MAX_JELLIES = 16;               // roster size on the AP

    // Apps (phones) cannot receive broadcasts on iOS, so the AP also sends every line
    // as unicast to subscribers: any sender of "HELLO <id> APP ..." for NET_SUB_TIMEOUT_MS.
    static constexpr int NET_MAX_SUBSCRIBERS = 4;
    static constexpr uint32_t NET_SUB_TIMEOUT_MS = 15000;
    static constexpr uint32_t NET_LEVEL_PERIOD_MS = 100;    // AP -> subscribers: "LEVEL <0..1>" for mic modes

    // --- Robustness ---
    // The hardware watchdog restarts a jelly whose core 0 (network) or core 1 (LEDs) has
    // stopped. Core 0 feeds it from the main loop, and only while core 1 keeps producing
    // frames: a frozen picture with a live network is a hang too.
    static constexpr uint32_t WATCHDOG_TIMEOUT_MS = 8000;     // longest stall before the reboot
    static constexpr uint32_t WATCHDOG_CORE1_STALL_MS = 2000; // no new frame for this long: stop feeding
    static constexpr uint32_t WATCHDOG_REASON_CORE1 = 0xC0DE0001u; // scratch[0] codes, printed at boot
    static constexpr uint32_t WATCHDOG_REASON_AP_DEAD = 0xC0DE0002u;
    static constexpr uint32_t WATCHDOG_REASON_FLASH = 0xC0DE0003u;

    // The bloom's look is remembered in flash (jell_settings.cpp) so a restarted jelly does
    // not come up bright in the default mode. Written only after the values stopped changing
    // for SETTINGS_SETTLE_MS and at most once per SETTINGS_MIN_INTERVAL_MS.
    static constexpr uint32_t SETTINGS_SETTLE_MS = 10000;
    static constexpr uint32_t SETTINGS_MIN_INTERVAL_MS = 60000;
};

// Checked here, after the class is complete, because a constexpr member function
// cannot be evaluated inside its own class definition.
static_assert(JellConfig::playlist_is_valid(), "the playlist must not contain itself");
#endif

#include "jell_settings.hpp"
#include <cstdio>
#include <cstring>
#include "pico/stdlib.h"
#include "pico/flash.h"
#include "hardware/flash.h"
#include "hardware/watchdog.h"
#include "jell_config.hpp"
#include "jell_flash.hpp"

namespace
{
    // The last sector of the flash; the linker script keeps the program below the last four.
    constexpr uint32_t SECTOR_OFFSET = PICO_FLASH_SIZE_BYTES - 1u * FLASH_SECTOR_SIZE;

    // Version 2 (1.2.0): the tentacles joined the record.
    struct Record
    {
        char magic[4];
        uint8_t version;
        uint8_t mode;
        uint8_t noodle_follow;
        uint8_t tentacles;       // this jelly's tentacles, never part of STATE
        float brightness;
        float hue_offset;
        float cycle_period_s;
        float sensitivity;
        float trim;              // this jelly's own microphone trim, never part of STATE
        uint8_t tentacle_leds;
        uint8_t pad[3];
        uint32_t check;
    };
    static_assert(sizeof(Record) == 36, "record layout");

    // Version 1 (before 1.2.0): read once after the update, so the look survives it.
    struct RecordV1
    {
        char magic[4];
        uint8_t version;
        uint8_t mode;
        uint8_t noodle_follow;
        uint8_t pad;
        float brightness;
        float hue_offset;
        float cycle_period_s;
        float sensitivity;
        float trim;
        uint32_t check;
    };
    static_assert(sizeof(RecordV1) == 32, "record layout");

    constexpr char MAGIC[4] = {'J', 'S', 'E', 'T'};
    constexpr uint8_t VERSION = 2;

    const uint8_t* sector() { return reinterpret_cast<const uint8_t*>(XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE + SECTOR_OFFSET); }
    const Record* stored() { return reinterpret_cast<const Record*>(sector()); }

    uint32_t fnv1a(const void* data, size_t n)
    {
        uint32_t h = 0x811c9dc5u;
        const uint8_t* p = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < n; i++)
            h = (h ^ p[i]) * 16777619u;
        return h;
    }

    // FNV-1a over everything before the checksum.
    uint32_t checksum(const Record& r) { return fnv1a(&r, offsetof(Record, check)); }

    bool valid(const Record& r)
    {
        return memcmp(r.magic, MAGIC, 4) == 0 && r.version == VERSION && r.check == checksum(r);
    }

    bool valid_v1(const RecordV1& r)
    {
        return memcmp(r.magic, MAGIC, 4) == 0 && r.version == 1 && r.check == fnv1a(&r, offsetof(RecordV1, check));
    }

    bool same(const Record& a, const Record& b)
    {
        return memcmp(&a, &b, offsetof(Record, check)) == 0;
    }

    Record g_wanted = {};          // what should be in flash
    bool g_have_wanted = false;
    uint64_t g_changed_us = 0;     // when g_wanted last changed
    uint64_t g_written_us = 0;     // when flash was last written
    int g_failures = 0;

    Settings::Local defaults() { return {JellConfig::DEFAULT_TRIM, JellConfig::DEFAULT_TENTACLES, JellConfig::DEFAULT_TENTACLE_LEDS}; }

    Settings::Local local_of(const Record& r) { return {r.trim, r.tentacles, r.tentacle_leds}; }

    void fill(Record& r, const JellState& s, const Settings::Local& local)
    {
        memset(&r, 0, sizeof r);
        memcpy(r.magic, MAGIC, 4);
        r.version = VERSION;
        r.mode = (uint8_t)s.mode;
        r.noodle_follow = s.noodle_follow ? 1 : 0;
        r.tentacles = (uint8_t)local.tentacles;
        r.brightness = s.brightness;
        r.hue_offset = s.hue_offset;
        r.cycle_period_s = s.cycle_period_s;
        r.sensitivity = s.sensitivity;
        r.trim = local.trim;
        r.tentacle_leds = (uint8_t)local.tentacle_leds;
        r.check = checksum(r);
    }

    void write_record(void* param)
    {
        // Runs with interrupts off and core 1 paused (flash_safe_execute).
        static uint8_t page[FLASH_PAGE_SIZE];
        memset(page, 0xFF, sizeof page);
        memcpy(page, param, sizeof(Record));
        flash_range_erase(SECTOR_OFFSET, FLASH_SECTOR_SIZE);
        flash_range_program(SECTOR_OFFSET, page, sizeof page);
    }

    void changed()
    {
        g_have_wanted = true;
        g_changed_us = time_us_64();
    }
}

bool Settings::load(JellState& state, Local& local)
{
    Record r;
    if (valid(*stored()))
    {
        r = *stored();
    }
    else
    {
        RecordV1 old;
        memcpy(&old, sector(), sizeof old);
        if (!valid_v1(old))
            return false;
        // Same fields, plus the tentacles at their defaults. Written again with the next change.
        JellState s{};
        s.mode = (JellConfig::DisplayMode)old.mode;
        s.noodle_follow = old.noodle_follow != 0;
        s.brightness = old.brightness;
        s.hue_offset = old.hue_offset;
        s.cycle_period_s = old.cycle_period_s;
        s.sensitivity = old.sensitivity;
        Local l = defaults();
        l.trim = old.trim;
        fill(r, s, l);
        r.mode = old.mode; // keep the raw byte; checked below like any stored value
        r.check = checksum(r);
    }
    if (r.mode < (uint8_t)JellConfig::DisplayMode::Count)
        state.mode = (JellConfig::DisplayMode)r.mode;
    state.noodle_follow = r.noodle_follow != 0;
    if (r.brightness >= 0.0f && r.brightness <= 1.0f) state.brightness = r.brightness;
    if (r.hue_offset >= 0.0f && r.hue_offset < 360.0f) state.hue_offset = r.hue_offset;
    if (r.cycle_period_s >= 1.0f && r.cycle_period_s <= 3600.0f) state.cycle_period_s = r.cycle_period_s;
    if (r.sensitivity >= JellConfig::SENS_MIN && r.sensitivity <= JellConfig::SENS_MAX) state.sensitivity = r.sensitivity;
    if (r.trim >= JellConfig::TRIM_MIN && r.trim <= JellConfig::TRIM_MAX) local.trim = r.trim;
    if (r.tentacles <= JellConfig::NUMBER_OF_TENTACLES) local.tentacles = r.tentacles;
    if (r.tentacle_leds <= JellConfig::NUMBER_LEDS_IN_EACH_TENTACLE) local.tentacle_leds = r.tentacle_leds;
    g_wanted = r;
    g_have_wanted = true;
    g_changed_us = 0; // nothing to write
    printf("settings: restored mode %d bright %.2f hue %.0f cycle %.1f noodle %d sens %.2f trim %.2f tentacles %dx%d\n",
           (int)state.mode, state.brightness, state.hue_offset, state.cycle_period_s,
           state.noodle_follow ? 1 : 0, state.sensitivity, local.trim, local.tentacles, local.tentacle_leds);
    return true;
}

void Settings::note(const JellState& state)
{
    Record r;
    fill(r, state, g_have_wanted ? local_of(g_wanted) : defaults());
    if (g_have_wanted && same(r, g_wanted))
        return;
    g_wanted = r;
    changed();
}

void Settings::note_trim(float trim)
{
    if (!g_have_wanted)
        fill(g_wanted, JellState{}, defaults());
    g_have_wanted = true;
    if (g_wanted.trim == trim)
        return;
    g_wanted.trim = trim;
    g_wanted.check = checksum(g_wanted);
    changed();
}

void Settings::note_tentacles(int tentacles, int tentacle_leds)
{
    if (!g_have_wanted)
        fill(g_wanted, JellState{}, defaults());
    g_have_wanted = true;
    if (g_wanted.tentacles == tentacles && g_wanted.tentacle_leds == tentacle_leds)
        return;
    g_wanted.tentacles = (uint8_t)tentacles;
    g_wanted.tentacle_leds = (uint8_t)tentacle_leds;
    g_wanted.check = checksum(g_wanted);
    changed();
}

void Settings::poll()
{
    if (!g_have_wanted || g_changed_us == 0)
        return;
    const uint64_t now = time_us_64();
    if (now - g_changed_us < (uint64_t)JellConfig::SETTINGS_SETTLE_MS * 1000)
        return;
    if (g_written_us != 0 && now - g_written_us < (uint64_t)JellConfig::SETTINGS_MIN_INTERVAL_MS * 1000)
        return;
    if (g_failures >= 2)
        return; // logged below; the look is cosmetic, no reboot over it
    if (valid(*stored()) && same(*stored(), g_wanted))
    {
        g_changed_us = 0;
        return;
    }

    const int rc = JellFlash::safe_execute(write_record, &g_wanted);

    g_written_us = time_us_64();
    if (rc != PICO_OK)
    {
        g_failures++;
        printf("settings: flash write failed (%d)%s\n", rc, g_failures >= 2 ? ", giving up until the next restart" : "");
        return;
    }
    g_failures = 0;
    g_changed_us = 0;
    printf("settings: saved mode %d bright %.2f sens %.2f trim %.2f tentacles %dx%d\n",
           (int)g_wanted.mode, g_wanted.brightness, g_wanted.sensitivity, g_wanted.trim,
           g_wanted.tentacles, g_wanted.tentacle_leds);
}

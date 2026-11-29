#include "jell_ota.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "pico/stdlib.h"
#include "pico/bootrom.h"
#include "pico/flash.h"
#include "hardware/flash.h"
#include "hardware/watchdog.h"
#include "hardware/regs/addressmap.h"
#include "boot/picobin.h"
#include "boot/picoboot_constants.h"
#include "boot/bootrom_constants.h"

#include "mbedtls/sha256.h"
#include "mbedtls/ecdsa.h"
#include "mbedtls/ecp.h"
#include "mbedtls/bignum.h"

#include "jell_config.hpp"
#include "jell_state.hpp"
#include "jell_flash.hpp"
#include "ota/ota_pubkey.h"

namespace
{
    enum class State : uint8_t { Idle, Receiving, Verifying, Failed, Rebooting };

    const char* state_name(State s)
    {
        switch (s)
        {
        case State::Receiving: return "receiving";
        case State::Verifying: return "verifying";
        case State::Failed: return "failed";
        case State::Rebooting: return "rebooting";
        default: return "idle";
        }
    }

    int g_running = -1;            // partition we booted from; -1 = no partition table
    bool g_buy_pending = false;    // booted on trial, not confirmed yet
    bool g_buy_failed = false;     // confirming failed: the other partition is still our fallback
    uint64_t g_boot_us = 0;

    volatile State g_ota = State::Idle;
    const char* volatile g_error = "";
    uint32_t g_size = 0;
    uint8_t g_sig[64];
    volatile uint32_t g_written = 0;

    // One chunk handed over from the web server (lwIP context) to the main loop.
    uint8_t g_chunk[OTA::CHUNK];
    volatile uint32_t g_chunk_off = 0;
    volatile uint32_t g_chunk_len = 0;
    volatile bool g_chunk_ready = false;
    volatile bool g_finish_requested = false;
    uint64_t g_reboot_at_us = 0;

    // The image's first 4 KB (with the IMAGE_DEF block the bootrom looks for) stay in RAM
    // until the signature has been checked. Only then does sector 0 of the target get
    // written, with the try-before-you-buy flag set. Until that moment the target partition
    // holds no bootable image, so nothing unsigned or half-written can ever be picked by the
    // bootrom, whatever happens to the transfer.
    uint8_t g_head[OTA::CHUNK];
    uint32_t g_head_len = 0;
    // Erase sector 0 of the target (at begin and after a failure), from the main loop.
    volatile bool g_erase_head_pending = false;
    bool g_retire_pending = false; // main loop only

    uint32_t offset_of(int partition)
    {
        return partition == 0 ? JellConfig::OTA_PART_A_OFFSET : JellConfig::OTA_PART_B_OFFSET;
    }
    uint32_t target_offset() { return offset_of(g_running == 0 ? 1 : 0); }
    int target_partition() { return g_running == 0 ? 1 : 0; }

    // Flash as stored, without the address translation the running partition sees.
    const uint8_t* raw_flash(uint32_t offset)
    {
        return reinterpret_cast<const uint8_t*>(XIP_NOCACHE_NOALLOC_NOTRANSLATE_BASE + offset);
    }

    void fail(const char* why)
    {
        g_error = why;
        g_ota = State::Failed;
        g_erase_head_pending = true; // no trace of the attempt may stay bootable
        // No printf: begin() runs in lwIP's interrupt context. OTA::poll() logs the change.
    }

    // ---- flash, with core 1 parked between frames (see jell_settings.cpp)

    struct FlashOp
    {
        uint32_t offset;     // sector-aligned flash offset
        const uint8_t* data; // nullptr = erase only
        uint32_t len;        // multiple of FLASH_PAGE_SIZE
    };

    void do_flash_op(void* param)
    {
        const FlashOp* op = static_cast<const FlashOp*>(param);
        flash_range_erase(op->offset, FLASH_SECTOR_SIZE);
        if (op->data != nullptr && op->len > 0)
            flash_range_program(op->offset, op->data, op->len);
    }

    bool flash_op(const FlashOp& op)
    {
        return JellFlash::safe_execute(do_flash_op, const_cast<FlashOp*>(&op)) == PICO_OK;
    }

    // The target partition is ours to overwrite only when we do not depend on it: while a
    // trial boot is unconfirmed it holds the image the bootrom falls back to.
    bool target_is_free() { return !g_buy_pending && !g_buy_failed; }

    // Anything that writes the target checks again: a begin may have slipped in just before
    // the trial run was found out to be unconfirmed.
    bool may_write_target()
    {
        if (target_is_free())
            return true;
        fail("the other partition is the fallback of an unconfirmed update");
        return false;
    }

    void erase_target_head()
    {
        g_erase_head_pending = false;
        if (!OTA::capable() || !target_is_free())
            return;
        const FlashOp op = {target_offset(), nullptr, 0};
        if (!flash_op(op))
            printf("ota: erasing the start of partition %d failed\n", target_partition());
    }

    // ---- the image

    // The IMAGE_DEF block the SDK puts near the start of every binary: marker, then an
    // IMAGE_TYPE item whose flags carry the try-before-you-buy bit. Returns the offset of
    // the flags halfword, or -1 when this does not look like an RP2350 image.
    int image_type_flags_at(const uint8_t* image, uint32_t len)
    {
        const uint32_t limit = len < 1024 ? len : 1024;
        for (uint32_t i = 0; i + 8 <= limit; i += 4)
        {
            uint32_t word;
            memcpy(&word, image + i, 4);
            if (word == PICOBIN_BLOCK_MARKER_START && image[i + 4] == PICOBIN_BLOCK_ITEM_1BS_IMAGE_TYPE)
                return (int)(i + 6);
        }
        return -1;
    }

    // The image is g_head (in RAM) followed by the rest, in flash.
    bool signature_ok(const uint8_t* rest, uint32_t len)
    {
        uint8_t hash[32];
        watchdog_update();
        mbedtls_sha256_context sha;
        mbedtls_sha256_init(&sha);
        int hrc = mbedtls_sha256_starts(&sha, 0);
        if (hrc == 0) hrc = mbedtls_sha256_update(&sha, g_head, g_head_len);
        if (hrc == 0 && len > g_head_len) hrc = mbedtls_sha256_update(&sha, rest + g_head_len, len - g_head_len);
        if (hrc == 0) hrc = mbedtls_sha256_finish(&sha, hash);
        mbedtls_sha256_free(&sha);
        if (hrc != 0)
            return false;
        watchdog_update();

        mbedtls_ecp_group grp;
        mbedtls_ecp_point q;
        mbedtls_mpi r, s;
        mbedtls_ecp_group_init(&grp);
        mbedtls_ecp_point_init(&q);
        mbedtls_mpi_init(&r);
        mbedtls_mpi_init(&s);
        int rc = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1);
        if (rc == 0) rc = mbedtls_ecp_point_read_binary(&grp, &q, OTA_PUBKEY, sizeof OTA_PUBKEY);
        if (rc == 0) rc = mbedtls_mpi_read_binary(&r, g_sig, 32);
        if (rc == 0) rc = mbedtls_mpi_read_binary(&s, g_sig + 32, 32);
        if (rc == 0) rc = mbedtls_ecdsa_verify(&grp, hash, sizeof hash, &q, &r, &s);
        mbedtls_mpi_free(&s);
        mbedtls_mpi_free(&r);
        mbedtls_ecp_point_free(&q);
        mbedtls_ecp_group_free(&grp);
        watchdog_update();
        return rc == 0;
    }

    void write_pending_chunk()
    {
        const uint32_t off = g_chunk_off;
        const uint32_t len = g_chunk_len;
        if (g_ota != State::Receiving || off != g_written || off + len > g_size)
        {
            g_chunk_ready = false;
            return; // refused in chunk() already; nothing to do
        }
        if (!may_write_target())
        {
            g_chunk_ready = false;
            return;
        }
        if (off == 0)
        {
            // The first chunk waits in RAM; sector 0 was erased by begin.
            memcpy(g_head, g_chunk, len);
            g_head_len = len;
            g_written = len;
            g_chunk_ready = false;
            return;
        }
        // Flash programs whole pages: pad the last chunk with erased bytes.
        const uint32_t padded = (len + FLASH_PAGE_SIZE - 1) / FLASH_PAGE_SIZE * FLASH_PAGE_SIZE;
        memset(g_chunk + len, 0xFF, padded - len);
        const FlashOp op = {target_offset() + off, g_chunk, padded};
        if (!flash_op(op))
            fail("flash write failed");
        else
            g_written = off + len;
        g_chunk_ready = false;
    }

    void verify_and_reboot()
    {
        if (g_ota != State::Receiving)
            return;
        if (g_written != g_size)
        {
            fail("image incomplete");
            return;
        }
        g_ota = State::Verifying;
        const uint8_t* image = raw_flash(target_offset());
        printf("ota: %lu bytes in partition %d, checking the signature\n", (unsigned long)g_size, target_partition());

        if (!may_write_target())
            return;
        const int flags_at = image_type_flags_at(g_head, g_head_len);
        if (flags_at < 0)
        {
            fail("not a JellyFloatOS image");
            return;
        }
        if (!signature_ok(image, g_size))
        {
            fail("signature does not match");
            return;
        }

        // Now sector 0: the head, marked try-before-you-buy, so the bootrom falls back if
        // the new image never confirms itself.
        memset(g_chunk, 0xFF, OTA::CHUNK);
        memcpy(g_chunk, g_head, g_head_len);
        uint16_t flags;
        memcpy(&flags, g_chunk + flags_at, 2);
        flags |= PICOBIN_IMAGE_TYPE_EXE_TBYB_BITS;
        memcpy(g_chunk + flags_at, &flags, 2);
        const FlashOp op = {target_offset(), g_chunk, OTA::CHUNK};
        if (!flash_op(op))
        {
            fail("flash write failed");
            return;
        }

        printf("ota: signature good, rebooting into partition %d on trial\n", target_partition());
        g_ota = State::Rebooting;
        g_reboot_at_us = time_us_64() + 800000; // let the status answer go out first
    }

    // A trial boot has proven itself: LEDs running, radio up, a few seconds in. Confirm it,
    // then retire the old image so the bootrom never picks it again.
    struct BuyOp
    {
        int rc;
    };

    void do_buy(void* param)
    {
        // The bootrom rewrites our first sector: flash must be quiet, and core 1 must not
        // run from flash meanwhile, which its park loop does. flash_safe_execute has it
        // waiting in RAM.
        static uint8_t work[4096];
        static_cast<BuyOp*>(param)->rc = rom_explicit_buy(work, sizeof work);
    }

    void buy_if_due()
    {
        if (!g_buy_pending || g_buy_failed)
            return;
        if (time_us_64() - g_boot_us < 5000000 || g_core1_frames < 100)
            return;
        // g_buy_pending stays set until the buy has succeeded: until then a begin is refused
        // and the other partition, our fallback, stays untouched.
        BuyOp op = {BOOTROM_OK};
        const int lock = JellFlash::safe_execute(do_buy, &op);
        const int rc = lock != PICO_OK ? lock : op.rc;
        if (rc != BOOTROM_OK)
        {
            // Keep the old image: the bootrom may still need it on the next restart. The status
            // keeps saying "trial", so the app does not report the update as done.
            g_buy_failed = true;
            g_error = "could not confirm the new firmware; it may go back to the old one on the next restart";
            printf("ota: confirming the update failed (%d); no new update until a restart\n", rc);
            return;
        }
        g_buy_pending = false;
        g_retire_pending = true;
        printf("ota: update confirmed\n");
    }

    // After a buy the old partition loses its image, so the bootrom never picks it again.
    // Retried until it works: the core-1 lockout can time out like any flash write.
    void retire_if_due()
    {
        static uint64_t next_try_us = 0;
        if (!g_retire_pending || time_us_64() < next_try_us)
            return;
        next_try_us = time_us_64() + 5000000;
        const int other = g_running == 0 ? 1 : 0;
        const FlashOp retire = {offset_of(other), nullptr, 0};
        if (flash_op(retire))
        {
            g_retire_pending = false;
            printf("ota: partition %d retired\n", other);
        }
    }
}

void OTA::init()
{
    g_boot_us = time_us_64();
    boot_info_t info;
    if (rom_get_boot_info(&info))
    {
        g_running = info.partition;
        g_buy_pending = (info.tbyb_and_update_info & BOOT_TBYB_AND_UPDATE_FLAG_BUY_PENDING) != 0;
    }
    if (g_running == 0 || g_running == 1)
        printf("ota: running from partition %d%s\n", g_running, g_buy_pending ? ", on trial" : "");
    else
        printf("ota: no partition table, updates need USB (tools/ota/ota_prepare.sh)\n");
}

bool OTA::capable()
{
    return g_running == 0 || g_running == 1;
}

void OTA::poll()
{
    buy_if_due();
    retire_if_due();
    if (g_erase_head_pending)
        erase_target_head();
    if (g_chunk_ready)
        write_pending_chunk();
    if (g_finish_requested)
    {
        g_finish_requested = false;
        verify_and_reboot();
    }
    // State changes made in lwIP context (begin, a refused begin) are logged here.
    static State logged = State::Idle;
    const State now_state = g_ota;
    if (now_state != logged)
    {
        if (now_state == State::Receiving)
            printf("ota: receiving %lu bytes for partition %d\n", (unsigned long)g_size, target_partition());
        else if (now_state == State::Failed)
            printf("ota: failed: %s\n", g_error);
        logged = now_state;
    }
    if (g_ota == State::Rebooting && time_us_64() >= g_reboot_at_us)
    {
        rom_reboot(REBOOT2_FLAG_REBOOT_TYPE_FLASH_UPDATE | REBOOT2_FLAG_NO_RETURN_ON_SUCCESS, 10,
                   XIP_BASE + target_offset(), 0);
    }
}

bool OTA::begin(const char* args)
{
    if (!capable())
    {
        g_error = "no partition table; update this jelly over USB once";
        return false;
    }
    // g_finish_requested: the last image is about to be checked; a begin now would be
    // accepted and then failed by that check.
    if (g_ota == State::Verifying || g_ota == State::Rebooting || g_chunk_ready || g_finish_requested)
        return false;
    if (!target_is_free())
    {
        g_error = g_buy_failed ? "the last update is not confirmed; restart the jelly first"
                               : "still confirming the last update; try again in a few seconds";
        return false;
    }
    char* end;
    const unsigned long size = strtoul(args, &end, 10);
    while (*end == ' ') end++;
    if (size == 0 || size > JellConfig::OTA_PART_SIZE || strlen(end) < 128)
    {
        fail("bad begin: expected size and 128 hex digits of signature");
        return false;
    }
    for (int i = 0; i < 64; i++)
    {
        char hex[3] = {end[2 * i], end[2 * i + 1], 0};
        char* e;
        g_sig[i] = (uint8_t)strtoul(hex, &e, 16);
        if (*e != 0)
        {
            fail("bad signature digits");
            return false;
        }
    }
    g_size = (uint32_t)size;
    g_written = 0;
    g_head_len = 0;
    g_error = "";
    g_erase_head_pending = true; // a bootable leftover from an earlier attempt goes first
    g_ota = State::Receiving;
    return true;
}

bool OTA::chunk(uint32_t offset, const uint8_t* data, uint32_t len)
{
    if (g_ota != State::Receiving || g_chunk_ready)
        return false;
    // Whole chunks only, except the last: a body cut short must never be taken for data.
    if (len == 0 || len > CHUNK || offset != g_written || offset % CHUNK != 0 || offset + len > g_size)
        return false;
    if (len != CHUNK && offset + len != g_size)
        return false;
    memcpy(g_chunk, data, len);
    g_chunk_off = offset;
    g_chunk_len = len;
    g_chunk_ready = true;
    return true;
}

bool OTA::finish()
{
    if (g_ota != State::Receiving)
        return false;
    g_finish_requested = true;
    return true;
}

size_t OTA::write_json(char* buf, size_t n)
{
    const int w = snprintf(buf, n,
        "{\"capable\":%s,\"running\":%d,\"target\":%d,\"trial\":%s,\"state\":\"%s\",\"written\":%lu,\"size\":%lu,"
        "\"busy\":%s,\"error\":\"%s\",\"version\":\"%s\",\"variant\":\"%s\"}",
        capable() ? "true" : "false", g_running, capable() ? target_partition() : -1, g_buy_pending ? "true" : "false",
        state_name(g_ota), (unsigned long)g_written, (unsigned long)g_size, g_chunk_ready ? "true" : "false",
        g_error, JellConfig::VERSION, JellConfig::VARIANT);
    return w < 0 ? 0 : ((size_t)w < n ? (size_t)w : n - 1);
}

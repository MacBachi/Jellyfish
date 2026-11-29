#include "jell_net.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "pico/unique_id.h"
#include "hardware/watchdog.h"
#include "jell_settings.hpp"
#include "jell_ota.hpp"
#include "pico/rand.h"
#include "lwip/udp.h"
#include "lwip/pbuf.h"
#include "lwip/netif.h"
#include "lwip/ip_addr.h"

extern "C"
{
#include "dhcpserver.h" // plain C from pico-examples
}
#include "jell_config.hpp"
#include "jell_state.hpp"
#include "jell_web.hpp"
#include "jell_findmy.hpp"

namespace
{
    constexpr uint32_t COUNTRY = CYW43_COUNTRY_WORLDWIDE;
    // One line on the wire. STATE and HELLO grow trailing fields over time; the mandatory
    // fields stay in front, so firmware that still cuts at 63 characters keeps following.
    constexpr size_t NET_LINE_MAX = 96;
    constexpr int RX_QUEUE_SIZE = 8;

    // ---- receive queue: filled by the lwIP callback (IRQ context), drained by poll() ----
    struct RxLine
    {
        char text[NET_LINE_MAX];
        uint64_t rx_us;  // when it arrived, for the time sync; 0 for a local line
        ip_addr_t from;  // sender, so the AP can answer apps by unicast
        u16_t from_port;
        bool local;      // from the web page: handled like a button press, announced to the bloom
    };
    RxLine rx_queue[RX_QUEUE_SIZE];
    volatile int rx_head = 0; // next slot to write
    volatile int rx_tail = 0; // next slot to read

    // ---- this jelly ----
    Net::Role role = Net::Role::Scanning;
    bool radio_ok = false;
    JellState state;            // core 0's master copy, published to core 1 with publish()
    char my_id[5] = "0000";     // last two bytes of the unique board id, as hex
    uint32_t id_hash = 0;
    udp_pcb* pcb = nullptr;
    dhcp_server_t dhcp;
    uint64_t current_rx_us = 0; // arrival time of the line being handled, 0 for local lines
    ip_addr_t current_from;     // sender of the line being handled (valid when current_rx_us != 0)
    u16_t current_from_port = 0;

    // ---- unicast subscribers (AP): apps that asked for copies of everything we broadcast ----
    struct Subscriber
    {
        bool used = false;
        ip_addr_t ip;
        u16_t port = 0;
        uint64_t last_seen_us = 0;
    };
    Subscriber subscribers[JellConfig::NET_MAX_SUBSCRIBERS];
    uint64_t next_level_us = 0;
    float last_level_sent = -1.0f;

    // ---- timers (all local time_us_64) ----
    uint64_t scan_deadline_us = 0;
    uint64_t join_deadline_us = 0;
    bool final_scan = false;         // waiting time is over, listening one last time before becoming AP
    bool final_scan_started = false;
    uint64_t next_state_us = 0;
    uint64_t last_state_sent_us = 0;
    uint64_t next_hello_us = 0;
    uint64_t hello_reply_due_us = 0;
    uint64_t ident_clear_us = 0;
    uint64_t last_state_rx_us = 0; // station: when the AP last spoke; its heartbeat is the keep-alive
    uint64_t next_ap_scan_us = 0;  // AP: next look for a rival network
    uint8_t ap_mac[6] = {};        // our own AP's MAC, so its beacon is not mistaken for a rival
    bool rejoining = false;           // lost an AP: the next scanning phase waits a fixed 60 s, no dice
    volatile bool rival_seen = false; // set in the scan callback, acted on in poll()
    uint8_t rival_bssid[6] = {};
    volatile uint32_t scan_results = 0;   // per scan, counted in the callback, reported from poll()
    volatile uint32_t scan_ours = 0;      // how many of them carried our network name
    bool ap_scan_running = false;
    bool ssid_seen = false;
    bool state_dirty = false;   // AP: send a STATE soon
    uint32_t last_local_beats = 0;
    uint64_t next_mic_log_us = 0;               // console: the microphone's calibration and bands, every 30 s
    volatile uint32_t dropped_datagrams = 0;    // receive queue full, counted in the lwIP callback
    uint32_t reported_datagram_drops = 0;
    int join_failures = 0;                      // joins that failed in a row since the last success
    int send_fail_streak = 0;                   // AP: broadcasts that failed in a row
    uint64_t next_ap_check_us = 0;              // AP: next self-check of the interface
    int ap_restarts = 0;                        // AP: interface restarts in a row without a successful send
    int led_state = -1;

    // ---- time sync (station) ----
    bool have_offset = false;
    int64_t offset_us = 0;
    int offset_log_counter = 0;
    // The last STATE samples of `ap_time - rx_time`. Delay only ever makes a sample smaller
    // (station power save holds broadcasts back until the next beacon, 10 to 300 ms), so
    // the best guess is the largest recent one; the offset slews towards it. Same scheme as
    // the app's TimeSync.
    static constexpr int OFFSET_WINDOW = 16;
    static constexpr int64_t OFFSET_JUMP_US = 500000;
    int64_t offset_samples[OFFSET_WINDOW];
    int offset_count = 0, offset_next = 0;
    int offset_low_streak = 0; // samples in a row far below: one late packet must not pull it back

    void offset_restart(int64_t fresh)
    {
        offset_samples[0] = fresh;
        offset_count = 1;
        offset_next = 1;
        offset_low_streak = 0;
        offset_us = fresh;
        have_offset = true;
    }

    // ---- roster (AP): who is here and which colour slot they got ----
    struct Member
    {
        char id[8]; // the same size as every parse buffer, so a stored id always matches again
        int slot;
        bool is_app;
        char ip[16];
        char version[16];  // as announced in HELLO; "?" when the jelly runs firmware that predates version reporting
        int modes;         // number of modes the jelly knows; 0 when unknown
        uint64_t last_seen_us;
        float level;       // microphone calibration as last announced in HELLO (1.2.0+), 0 when unknown
        float floor;
        float ceil;
        float trim;
        int tentacles;     // tentacles fitted and their LEDs as announced in HELLO (1.2.0+), -1 when unknown
        int tentacle_leds;
    };
    Member roster[JellConfig::NET_MAX_JELLIES];
    int roster_count = 0;

    // ------------------------------------------------------------------ helpers

    void log(const char* fmt, ...)
    {
        printf("[%8lu ms] net: ", (unsigned long)(time_us_64() / 1000));
        va_list args;
        va_start(args, fmt);
        vprintf(fmt, args);
        va_end(args);
        printf("\n");
    }

    void publish()
    {
        g_state.write(state);
    }

    int itf()
    {
        return role == Net::Role::AccessPoint ? CYW43_ITF_AP : CYW43_ITF_STA;
    }

    bool interface_up()
    {
        return radio_ok && (role == Net::Role::AccessPoint || role == Net::Role::Station);
    }

    const char* my_ip()
    {
        if (!interface_up())
            return "0.0.0.0";
        return ip4addr_ntoa(netif_ip4_addr(&cyw43_state.netif[itf()]));
    }

    // Must be called with the lwIP lock held.
    err_t send_datagram(const char* line, const ip_addr_t* to, u16_t port)
    {
        const size_t len = strlen(line);
        pbuf* p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)len, PBUF_RAM);
        if (p == nullptr)
            return ERR_MEM;
        memcpy(p->payload, line, len);
        const err_t err = udp_sendto_if(pcb, p, to, port, &cyw43_state.netif[itf()]);
        pbuf_free(p);
        return err;
    }

    // Unicast one line to every current subscriber. Must be called with the lwIP lock held.
    void send_to_subscribers_locked(const char* line)
    {
        for (Subscriber& s : subscribers)
            if (s.used)
                send_datagram(line, &s.ip, s.port);
    }

    // Send one line to everyone on the jelly network: broadcast, plus a unicast copy to
    // each subscriber. No-op until an interface is up.
    void send_line(const char* line)
    {
        if (!interface_up() || pcb == nullptr)
            return;

        cyw43_arch_lwip_begin();
        ip_addr_t bcast;
        IP4_ADDR(ip_2_ip4(&bcast), 192, 168, 4, 255);
        const err_t err = send_datagram(line, &bcast, JellConfig::NET_PORT);
        if (err == ERR_MEM)
        {
            // Out of buffers (stalled web connections hold the heap for a while): not a dead
            // interface, and restarting it would drop the whole bloom without freeing any.
            log("send failed, no memory: %s", line);
        }
        else if (err != ERR_OK)
        {
            log("send failed (%d): %s", (int)err, line);
            send_fail_streak++;
        }
        else
        {
            send_fail_streak = 0;
            ap_restarts = 0;
        }
        send_to_subscribers_locked(line);
        cyw43_arch_lwip_end();

        if (strncmp(line, "STATE", 5) != 0 && strncmp(line, "TEMPO", 5) != 0)
            log("tx %s", line);
    }

    // Send one line to the subscribers only (no broadcast); for the LEVEL stream.
    void send_subscribers_only(const char* line)
    {
        if (!interface_up() || pcb == nullptr)
            return;
        cyw43_arch_lwip_begin();
        send_to_subscribers_locked(line);
        cyw43_arch_lwip_end();
    }

    // Send one line to a single address (an app answering our roster replay, say).
    void send_to(const char* line, const ip_addr_t* ip, u16_t port)
    {
        if (!interface_up() || pcb == nullptr)
            return;
        cyw43_arch_lwip_begin();
        send_datagram(line, ip, port);
        cyw43_arch_lwip_end();
    }

    bool any_subscriber()
    {
        for (const Subscriber& s : subscribers)
            if (s.used)
                return true;
        return false;
    }

    void subscriber_seen(const ip_addr_t* ip, u16_t port)
    {
        Subscriber* free_slot = nullptr;
        for (Subscriber& s : subscribers)
        {
            if (s.used && ip_addr_cmp(&s.ip, ip) && s.port == port)
            {
                s.last_seen_us = time_us_64();
                return;
            }
            if (!s.used && free_slot == nullptr)
                free_slot = &s;
        }
        if (free_slot == nullptr)
        {
            log("subscriber list full, ignoring %s", ipaddr_ntoa(ip));
            return;
        }
        free_slot->used = true;
        free_slot->ip = *ip;
        free_slot->port = port;
        free_slot->last_seen_us = time_us_64();
        log("new subscriber %s:%u", ipaddr_ntoa(ip), (unsigned)port);
    }

    void expire_subscribers(uint64_t now)
    {
        for (Subscriber& s : subscribers)
        {
            if (s.used && now - s.last_seen_us > (uint64_t)JellConfig::NET_SUB_TIMEOUT_MS * 1000)
            {
                log("subscriber %s:%u timed out", ipaddr_ntoa(&s.ip), (unsigned)s.port);
                s.used = false;
            }
        }
    }

    void send_state()
    {
        char line[NET_LINE_MAX];
        snprintf(line, sizeof line, "STATE %d %.2f %.0f %.1f %llu %s %d %lu %.2f",
                 (int)state.mode, state.brightness, state.hue_offset, state.cycle_period_s,
                 (unsigned long long)time_us_64(), my_id, state.noodle_follow ? 1 : 0,
                 (unsigned long)state.beat_count, state.sensitivity);
        send_line(line);
        last_state_sent_us = time_us_64();
        next_state_us = last_state_sent_us + (uint64_t)JellConfig::NET_STATE_PERIOD_MS * 1000;
        state_dirty = false;

        // The tempo our microphone hears, as period, the master time of a beat, confidence.
        // Stations run their tempo-driven modes on it (jell_state.hpp).
        const float period_s = g_local_tempo_period_s;
        if (period_s > 0.0f)
        {
            const uint64_t period_us = (uint64_t)(period_s * 1e6f);
            const uint64_t anchor_us = time_us_64() - (uint64_t)(g_local_phase * (float)period_us);
            snprintf(line, sizeof line, "TEMPO %lu %llu %.2f",
                     (unsigned long)period_us, (unsigned long long)anchor_us, g_local_conf);
            send_line(line);
        }
    }

    // HELLO <id> <role> <slot> <ip> <version> <modes>. Older firmware sends only the first
    // four fields and ignores the rest when it receives them.
    // HELLO <id> <role> <slot> <ip> <version> <modes> [<level> <floor> <ceil> <trim>
    // <tentacles> <leds>]: since 1.2.0 the microphone's calibration, so the roster can show
    // whether the jellies hear alike, and the tentacles the jelly counts for its current.
    void format_hello(char* line, size_t n, const char* id, const char* their_role, int slot,
                      const char* ip, const char* version, int modes,
                      float level, float floor, float ceil, float trim, int tentacles, int tentacle_leds)
    {
        if (tentacles >= 0)
            snprintf(line, n, "HELLO %s %s %d %s %s %d %.2f %.0f %.0f %.2f %d %d", id, their_role, slot, ip, version,
                     modes, level, floor, ceil, trim, tentacles, tentacle_leds);
        else
            snprintf(line, n, "HELLO %s %s %d %s %s %d %.2f %.0f %.0f %.2f", id, their_role, slot, ip, version,
                     modes, level, floor, ceil, trim);
    }

    void send_hello()
    {
        char line[NET_LINE_MAX];
        format_hello(line, sizeof line, my_id, state.is_ap ? "AP" : "STA", state.slot, my_ip(),
                     JellConfig::VERSION, (int)JellConfig::DisplayMode::Count,
                     g_local_level, g_local_floor, g_local_ceiling, g_trim, g_tentacles, g_tentacle_leds);
        send_line(line);
    }

    // Tell one app who is here: ourselves, then every member heard from recently.
    void replay_roster_to(const ip_addr_t* ip, u16_t port)
    {
        char line[NET_LINE_MAX];
        format_hello(line, sizeof line, my_id, "AP", state.slot, my_ip(),
                     JellConfig::VERSION, (int)JellConfig::DisplayMode::Count,
                     g_local_level, g_local_floor, g_local_ceiling, g_trim, g_tentacles, g_tentacle_leds);
        send_to(line, ip, port);

        const uint64_t now = time_us_64();
        for (int i = 0; i < roster_count; i++)
        {
            const Member& m = roster[i];
            if (now - m.last_seen_us > (uint64_t)JellConfig::NET_MEMBER_TIMEOUT_MS * 1000)
                continue;
            format_hello(line, sizeof line, m.id, m.is_app ? "APP" : "STA", m.slot, m.ip, m.version, m.modes,
                         m.level, m.floor, m.ceil, m.trim, m.tentacles, m.tentacle_leds);
            send_to(line, ip, port);
        }
    }

    // ------------------------------------------------------------------ lwIP / cyw43 callbacks

    // IRQ context: copy the datagram into the queue, nothing else.
    void on_udp_recv(void*, udp_pcb*, pbuf* p, const ip_addr_t* from, u16_t from_port)
    {
        if (p == nullptr)
            return;

        // Never act on our own broadcasts, should the radio ever reflect them back.
        // (The AP re-sends a BEAT it receives, which would otherwise loop forever.)
        if (interface_up() && from != nullptr
            && ip4_addr_cmp(ip_2_ip4(from), netif_ip4_addr(&cyw43_state.netif[itf()])))
        {
            pbuf_free(p);
            return;
        }

        const int next = (rx_head + 1) % RX_QUEUE_SIZE;
        if (next != rx_tail)
        {
            RxLine& slot = rx_queue[rx_head];
            const u16_t n = pbuf_copy_partial(p, slot.text, NET_LINE_MAX - 1, 0);
            slot.text[n] = 0;
            for (char* c = slot.text; *c; ++c)
                if (*c == '\r' || *c == '\n')
                {
                    *c = 0;
                    break;
                }
            slot.rx_us = time_us_64();
            if (from != nullptr)
                slot.from = *from;
            else
                ip_addr_set_zero(&slot.from);
            slot.from_port = from_port;
            slot.local = false;
            rx_head = next;
        }
        else
        {
            dropped_datagrams = dropped_datagrams + 1;
        }
        pbuf_free(p);
    }

    // Append one JSON-escaped string (ids, versions and addresses only hold plain ASCII,
    // so this just guards the quotes and backslashes). Returns characters written.
    int json_string(char* out, size_t n, const char* s)
    {
        size_t i = 0;
        if (i < n) out[i++] = '"';
        for (; *s && i + 2 < n; ++s)
        {
            if (*s == '"' || *s == '\\')
                out[i++] = '\\';
            out[i++] = (*s >= 32 && *s < 127) ? *s : '?';
        }
        if (i < n) out[i++] = '"';
        if (i < n) out[i] = 0;
        return (int)i;
    }

    // Runs in the WLAN driver's background context, not the main loop. Nothing here may
    // touch stdio: the USB stack is not re-entrant, and a printf from this context while
    // the main loop is printing can leave USB dead with the jelly still enumerated. The
    // sighting is recorded and logged from poll().
    volatile int found_rssi = 0;
    volatile bool found_unlogged = false;
    volatile uint32_t dropped_web_commands = 0; // counted in lwIP context, reported from poll()
    uint32_t reported_drops = 0;

    int on_scan_result(void*, const cyw43_ev_scan_result_t* result)
    {
        if (result == nullptr)
            return 0;
        scan_results = scan_results + 1;

        const size_t want = strlen(JellConfig::WIFI_SSID);
        if (result->ssid_len != want || memcmp(result->ssid, JellConfig::WIFI_SSID, want) != 0)
            return 0;
        scan_ours = scan_ours + 1;

        if (::role == Net::Role::AccessPoint)
        {
            // Our own beacon comes back in the scan; anyone else on this name is a rival.
            if (memcmp(result->bssid, ap_mac, 6) != 0 && !rival_seen)
            {
                memcpy(rival_bssid, result->bssid, 6);
                rival_seen = true;
            }
            return 0;
        }

        if (!ssid_seen)
        {
            found_rssi = (int)result->rssi;
            found_unlogged = true;
        }
        ssid_seen = true;
        return 0;
    }

    uint64_t scan_started_us = 0;

    // A scan that did not start is retried after a pause, not on the very next poll.
    uint64_t scan_retry_us = 0;
    uint64_t final_scan_since_us = 0; // when the election's last listen was due

    bool start_scan()
    {
        const uint64_t now = time_us_64();
        if (now < scan_retry_us)
            return false;
        cyw43_wifi_scan_options_t opts = {};
        const int err = cyw43_wifi_scan(&cyw43_state, &opts, nullptr, on_scan_result);
        if (err != 0)
        {
            log("scan start failed (%d)", err);
            scan_retry_us = now + 500000;
            return false;
        }
        scan_started_us = now;
        return true;
    }

    // A scan the chip never reports as finished would keep the election waiting forever.
    bool scan_stuck(uint64_t now)
    {
        return scan_started_us != 0 && now > scan_started_us
            && now - scan_started_us > (uint64_t)JellConfig::NET_SCAN_STUCK_MS * 1000;
    }

    // ------------------------------------------------------------------ role transitions

    // Start (or restart) the election: listen for an existing network for a random
    // 10..120 s, joining it as soon as it shows up. Only if nothing appears in that time,
    // and one more full scan afterwards, does this jelly become the AP.
    // keep_deadline: a join attempt failed; carry on with the election already running
    // instead of starting a fresh wait, so a network that refuses us cannot keep us
    // scanning forever.
    void set_scanning(bool keep_deadline = false)
    {
        role = Net::Role::Scanning;
        ssid_seen = false;
        final_scan = false;
        final_scan_started = false;

        const uint64_t now = time_us_64();
        if (keep_deadline && scan_deadline_us > now)
        {
            log("election continues, %lu ms left", (unsigned long)((scan_deadline_us - now) / 1000));
            start_scan();
            return;
        }

        const uint32_t span_ms = JellConfig::NET_ELECTION_MAX_MS - JellConfig::NET_ELECTION_MIN_MS;
        uint32_t wait_ms = JellConfig::NET_ELECTION_MIN_MS + get_rand_32() % (span_ms + 1);
        if (rejoining)
        {
            // Not a cold start: the network we were on has probably just restarted. The
            // jitter keeps the stations that lost the same AP from all becoming APs at once.
            wait_ms = JellConfig::NET_REJOIN_WAIT_MS + get_rand_32() % (JellConfig::NET_REJOIN_JITTER_MS + 1);
            rejoining = false;
        }
        scan_deadline_us = now + (uint64_t)wait_ms * 1000;

        log("election: listening for %s, becoming AP in %lu ms unless one appears",
            JellConfig::WIFI_SSID, (unsigned long)wait_ms);
        start_scan();
    }

    // A join did not work out: leave whatever half-state the chip is in (a scan while still
    // associated never finishes) and go on scanning. After a few failures in a row the
    // network is probably not for us right now; hold a normal election instead.
    void join_failed(const char* why)
    {
        cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
        join_failures++;
        if (join_failures < JellConfig::NET_JOIN_MAX_FAILURES)
        {
            log("join failed (%s), scanning again", why);
            set_scanning(true);
        }
        else
        {
            log("join failed (%s) %d times, giving up on this network for now", why, join_failures);
            join_failures = 0;
            set_scanning(false);
        }
    }

    void set_joining()
    {
        const int err = cyw43_arch_wifi_connect_async(JellConfig::WIFI_SSID, JellConfig::WIFI_PASSWORD,
                                                      CYW43_AUTH_WPA2_AES_PSK);
        if (err != 0)
        {
            char why[24];
            snprintf(why, sizeof why, "connect_async %d", err);
            join_failed(why);
            return;
        }
        role = Net::Role::Joining;
        join_deadline_us = time_us_64() + (uint64_t)JellConfig::NET_JOIN_TIMEOUT_MS * 1000;
        log("joining %s", JellConfig::WIFI_SSID);
    }

    void set_station()
    {
        role = Net::Role::Station;
        state.is_ap = false;
        state.follow_network_beats = true;
        state.slot = -1;
        state.time_offset_us = 0;
        have_offset = false;
        join_failures = 0;
        publish();
        log("joined as station, ip %s", my_ip());
        last_state_rx_us = time_us_64();
        send_hello();
        next_hello_us = time_us_64() + (uint64_t)JellConfig::NET_HELLO_RETRY_MS * 1000;
    }

    // The AP is gone: keep showing the last state on our own and start a new election.
    void lost_ap();

    // Two APs on one name: the lower MAC yields. Both sides apply the same rule, so
    // exactly one of them ends up here.
    void step_down(const uint8_t* rival)
    {
        log("second AP %02x:%02x:%02x:%02x:%02x:%02x on %s; ours is %02x:%02x:%02x:%02x:%02x:%02x, stepping down to join it",
            rival[0], rival[1], rival[2], rival[3], rival[4], rival[5], JellConfig::WIFI_SSID,
            ap_mac[0], ap_mac[1], ap_mac[2], ap_mac[3], ap_mac[4], ap_mac[5]);
        cyw43_arch_lwip_begin(); // raw lwIP calls; lwIP itself runs in the WLAN interrupt
        dhcp_server_deinit(&dhcp);
        cyw43_arch_lwip_end();
        cyw43_arch_disable_ap_mode();
        for (Subscriber& s : subscribers)
            s.used = false;
        roster_count = 0;
        state.is_ap = false;
        state.slot = -1;
        publish();
        lost_ap(); // scans, finds the other AP, joins it
    }

    void lost_ap()
    {
        rejoining = true;
        state.follow_network_beats = false; // back to our own microphone until a new AP is found
        // The AP's tempo keeps running on our own clock (jell_state.hpp) until it fades.
        state.tempo_anchor_master_us -= state.time_offset_us;
        state.time_offset_us = 0;
        state.ident_start_master_us = 0;
        publish();
        // Still associated, the chip never finishes a scan: leave first, then look around.
        cyw43_wifi_leave(&cyw43_state, CYW43_ITF_STA);
        set_scanning();
    }

    // DHCP hands out addresses in lwIP context; the console line is printed from poll().
    void log_dhcp_lease()
    {
        static uint32_t logged = 0;
        if (dhcp.acks == logged)
            return;
        logged = dhcp.acks;
        log("dhcp: %02x:%02x:%02x:%02x:%02x:%02x has 192.168.4.%u",
            dhcp.last_mac[0], dhcp.last_mac[1], dhcp.last_mac[2], dhcp.last_mac[3], dhcp.last_mac[4],
            dhcp.last_mac[5], (unsigned)dhcp.last_ip);
    }

    void become_ap()
    {
        // The station interface stays up: the AP keeps scanning for a rival network.
        cyw43_arch_enable_ap_mode(JellConfig::WIFI_SSID, JellConfig::WIFI_PASSWORD, CYW43_AUTH_WPA2_AES_PSK);
        cyw43_wifi_get_mac(&cyw43_state, CYW43_ITF_AP, ap_mac);
        rival_seen = false;
        next_ap_scan_us = time_us_64() + (uint64_t)JellConfig::NET_AP_SCAN_PERIOD_MS * 1000;

        ip_addr_t gw, mask;
        IP4_ADDR(ip_2_ip4(&gw), 192, 168, 4, 1);
        IP4_ADDR(ip_2_ip4(&mask), 255, 255, 255, 0);
        cyw43_arch_lwip_begin();
        dhcp_server_init(&dhcp, &gw, &mask);
        cyw43_arch_lwip_end();

        role = Net::Role::AccessPoint;
        state.is_ap = true;
        state.follow_network_beats = false;
        state.slot = 0;
        state.time_offset_us = 0;
        state.tempo_period_us = 0; // the AP's own tracker is the bloom's tempo now
        publish();

        roster_count = 0;
        int max_stas = 0;
        cyw43_wifi_ap_get_max_stas(&cyw43_state, &max_stas);
        log("no AP found, now access point %s at %s (max stations %d)", JellConfig::WIFI_SSID, my_ip(), max_stas);

        send_hello();
        next_state_us = time_us_64() + 200000; // first heartbeat shortly after
    }

    // The AP's own interface stopped working: bring it down and up again. Stations notice
    // the gap and rejoin; the roster is rebuilt from their hellos.
    void restart_ap_interface()
    {
        cyw43_arch_lwip_begin(); // raw lwIP calls; lwIP itself runs in the WLAN interrupt
        dhcp_server_deinit(&dhcp);
        cyw43_arch_lwip_end();
        cyw43_arch_disable_ap_mode();
        for (Subscriber& sub : subscribers)
            sub.used = false;
        send_fail_streak = 0;
        become_ap();
    }

    // ------------------------------------------------------------------ roster (AP)

    Member* roster_find(const char* id)
    {
        for (int i = 0; i < roster_count; i++)
            if (strcmp(roster[i].id, id) == 0)
                return &roster[i];
        return nullptr;
    }

    void roster_seen(const char* id, bool is_station, bool is_app, const char* ip, const char* version, int modes,
                     float level, float floor, float ceil, float trim, int tentacles, int tentacle_leds)
    {
        Member* m = roster_find(id);
        if (m == nullptr)
        {
            if (roster_count < JellConfig::NET_MAX_JELLIES)
            {
                m = &roster[roster_count];
                m->slot = roster_count + 1; // slot 0 is the AP itself
                roster_count++;
            }
            else
            {
                // Full: a member nobody has heard from for NET_MEMBER_TIMEOUT_MS hands its
                // slot to the newcomer (a phone reconnecting under a new id would otherwise
                // fill the roster for good).
                const uint64_t now = time_us_64();
                Member* oldest = nullptr;
                for (int i = 0; i < roster_count; i++)
                {
                    const uint64_t age = now > roster[i].last_seen_us ? now - roster[i].last_seen_us : 0;
                    if (age > (uint64_t)JellConfig::NET_MEMBER_TIMEOUT_MS * 1000
                        && (oldest == nullptr || roster[i].last_seen_us < oldest->last_seen_us))
                        oldest = &roster[i];
                }
                if (oldest == nullptr)
                {
                    log("roster full, ignoring %s", id);
                    return;
                }
                log("roster full, %s takes slot %d from silent %s", id, oldest->slot, oldest->id);
                m = oldest;
            }
            strncpy(m->id, id, sizeof m->id - 1);
            m->id[sizeof m->id - 1] = 0;
            log("new %s %s gets slot %d, version %s, %d modes", is_app ? "app" : "jelly", id, m->slot, version, modes);
        }
        m->last_seen_us = time_us_64();
        m->is_app = is_app;
        strncpy(m->ip, ip, sizeof m->ip - 1);
        m->ip[sizeof m->ip - 1] = 0;
        strncpy(m->version, version, sizeof m->version - 1);
        m->version[sizeof m->version - 1] = 0;
        m->modes = modes;
        m->level = level;
        m->floor = floor;
        m->ceil = ceil;
        m->trim = trim;
        m->tentacles = tentacles;
        m->tentacle_leds = tentacle_leds;

        if (is_station || is_app)
        {
            char line[NET_LINE_MAX];
            snprintf(line, sizeof line, "SLOT %s %d", id, m->slot);
            send_line(line);
        }
    }

    // ------------------------------------------------------------------ parsing
    // Small cursor-based tokenizers; strtof/strtol instead of sscanf, which may lack
    // floating point support in the C library the SDK links.

    // The next space-separated word. One that does not fit is consumed whole and refused:
    // cut short, its tail used to become the next field, and a long id was stored
    // truncated, so it never matched itself again.
    bool next_word(const char*& p, char* out, size_t n)
    {
        while (*p == ' ')
            p++;
        size_t i = 0;
        while (*p && *p != ' ' && i < n - 1)
            out[i++] = *p++;
        out[i] = 0;
        if (*p && *p != ' ')
        {
            while (*p && *p != ' ')
                p++;
            out[0] = 0;
            return false;
        }
        return i > 0;
    }

    // Only letters, digits and the characters in `extra`. Roster fields end up on the web
    // page and in the app; nothing else is let through, so no field can carry markup.
    bool plain_word(const char* w, const char* extra)
    {
        if (*w == 0)
            return false;
        for (; *w; w++)
            if (!isalnum((unsigned char)*w) && strchr(extra, *w) == nullptr)
                return false;
        return true;
    }

    bool next_int(const char*& p, int& out)
    {
        char* end;
        const long v = strtol(p, &end, 10);
        if (end == p)
            return false;
        p = end;
        out = (int)v;
        return true;
    }

    bool next_float(const char*& p, float& out)
    {
        char* end;
        const float v = strtof(p, &end);
        // strtof takes "nan" and "inf", and NaN slips through every `v < lo ? lo : ...`
        // clamp; one would end up in STATE, the settings and the status JSON of every jelly.
        if (end == p || !std::isfinite(v))
            return false;
        p = end;
        out = v;
        return true;
    }

    bool next_u64(const char*& p, uint64_t& out)
    {
        char* end;
        const unsigned long long v = strtoull(p, &end, 10);
        if (end == p)
            return false;
        p = end;
        out = v;
        return true;
    }

    // ------------------------------------------------------------------ commands

    void set_mode(int mode, bool announce)
    {
        constexpr int count = (int)JellConfig::DisplayMode::Count;
        mode = ((mode % count) + count) % count;
        if ((int)state.mode != mode)
        {
            state.mode = (JellConfig::DisplayMode)mode;
            publish();
            Settings::note(state);
            state_dirty = true;
        }
        if (announce)
        {
            char line[NET_LINE_MAX];
            snprintf(line, sizeof line, "MODE %d", mode);
            send_line(line);
        }
    }

    void apply_state_line(const char* args)
    {
        int mode;
        float bright, hue, cycle;
        uint64_t ap_time;
        char ap_id[8];
        const char* p = args;
        if (!next_int(p, mode) || !next_float(p, bright) || !next_float(p, hue) || !next_float(p, cycle)
            || !next_u64(p, ap_time) || !next_word(p, ap_id, sizeof ap_id))
        {
            log("bad STATE: %s", args);
            return;
        }

        if (role != Net::Role::Station)
            return; // the AP is the source of truth; other APs are a phase-C problem
        last_state_rx_us = time_us_64();

        bool changed = false;
        constexpr int count = (int)JellConfig::DisplayMode::Count;
        if (mode >= 0 && mode < count && (int)state.mode != mode)
        {
            state.mode = (JellConfig::DisplayMode)mode;
            changed = true;
            log("mode %d from the AP", mode);
        }
        // The same bounds as the BRIGHT, HUE and CYCLE commands: an AP is only another jelly.
        bright = bright < 0.0f ? 0.0f : (bright > 1.0f ? 1.0f : bright);
        hue = fmodf(hue, 360.0f);
        if (hue < 0.0f) hue += 360.0f;
        cycle = cycle < 1.0f ? 1.0f : (cycle > 3600.0f ? 3600.0f : cycle);
        if (state.brightness != bright) { state.brightness = bright; changed = true; }
        if (state.hue_offset != hue) { state.hue_offset = hue; changed = true; }
        if (state.cycle_period_s != cycle) { state.cycle_period_s = cycle; changed = true; }

        // Trailing field, added after 1.1.0: an AP that does not send it leaves ours alone.
        int noodle = state.noodle_follow ? 1 : 0;
        if (next_int(p, noodle) && state.noodle_follow != (noodle != 0))
        {
            state.noodle_follow = noodle != 0;
            changed = true;
        }

        // Trailing fields, added in 1.2.0: the AP's beat count (adopted when it is ahead of
        // ours, or far behind, which means the AP restarted) and the bloom's sensitivity.
        uint64_t beats;
        if (next_u64(p, beats))
        {
            const uint32_t n = (uint32_t)beats;
            const int32_t ahead = (int32_t)(n - state.beat_count);
            if (ahead > 0 || ahead < -8)
            {
                state.beat_count = n;
                changed = true;
            }
        }
        float sens;
        if (next_float(p, sens))
        {
            sens = sens < JellConfig::SENS_MIN ? JellConfig::SENS_MIN : (sens > JellConfig::SENS_MAX ? JellConfig::SENS_MAX : sens);
            if (state.sensitivity != sens)
            {
                state.sensitivity = sens;
                changed = true;
            }
        }

        // Time sync: the AP's clock at send time versus our clock at arrival.
        if (current_rx_us != 0)
        {
            const int64_t fresh = (int64_t)ap_time - (int64_t)current_rx_us;
            if (!have_offset)
            {
                offset_restart(fresh);
                log("time offset %lld us", (long long)offset_us);
            }
            else
            {
                const int64_t delta = fresh - offset_us;
                // A big step up is the AP's clock jumping (another AP, or it restarted):
                // follow at once. A big step down is usually one packet held back; follow
                // only when three in a row say so.
                offset_low_streak = delta < -OFFSET_JUMP_US ? offset_low_streak + 1 : 0;
                if (delta > OFFSET_JUMP_US || offset_low_streak >= 3)
                {
                    offset_restart(fresh);
                    log("time offset jumped to %lld us (delta %lld)", (long long)offset_us, (long long)delta);
                }
                else if (offset_low_streak == 0)
                {
                    offset_samples[offset_next] = fresh;
                    offset_next = (offset_next + 1) % OFFSET_WINDOW;
                    if (offset_count < OFFSET_WINDOW)
                        offset_count++;
                    int64_t best = offset_samples[0];
                    for (int i = 1; i < offset_count; i++)
                        best = std::max(best, offset_samples[i]);
                    offset_us += (best - offset_us) / 4; // slew
                    if (++offset_log_counter % 10 == 0)
                        log("time offset %lld us (delta %lld)", (long long)offset_us, (long long)delta);
                }
            }
            if (state.time_offset_us != offset_us)
            {
                state.time_offset_us = offset_us;
                changed = true;
            }
        }

        if (changed)
        {
            publish();
            Settings::note(state);
        }
    }

    void start_ident(int64_t start_master_us)
    {
        state.ident_start_master_us = start_master_us;
        publish();
        ident_clear_us = time_us_64()
            + (uint64_t)(JellConfig::IDENT_BLINK_PERIOD_S * JellConfig::IDENT_BLINKS * 1e6f) + 500000;
    }

    // Status on the onboard LED: fast blink = looking, solid = AP, slow blink = station.
    void update_led(uint64_t now_us)
    {
        if (!radio_ok)
            return;
        int on;
        switch (role)
        {
        case Net::Role::AccessPoint: on = 1; break;
        case Net::Role::Station: on = (int)((now_us / 500000) % 2); break;
        default: on = (int)((now_us / 100000) % 2); break;
        }
        if (on != led_state)
        {
            cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, on);
            led_state = on;
        }
    }
}

// ---------------------------------------------------------------------- public API

Net::Role Net::role()
{
    return ::role;
}

void Net::handle_line(const char* line, bool local)
{
    char verb[16];
    const char* args = line;
    if (!next_word(args, verb, sizeof verb))
        return;
    for (char* c = verb; *c; ++c)
        *c = (char)toupper((unsigned char)*c);
    while (*args == ' ')
        args++;

    if (!local && strcmp(verb, "STATE") != 0 && strcmp(verb, "TEMPO") != 0)
        log("rx %s", line);

    char out[NET_LINE_MAX];

    if (strcmp(verb, "MODE") == 0)
    {
        int mode;
        if (next_int(args, mode))
            set_mode(mode, local);
    }
    else if (strcmp(verb, "NEXT") == 0)
    {
        set_mode((int)state.mode + 1, true); // always announce the absolute result
    }
    else if (strcmp(verb, "PREV") == 0)
    {
        set_mode((int)state.mode - 1, true);
    }
    else if (strcmp(verb, "BRIGHT") == 0)
    {
        float v;
        if (next_float(args, v))
        {
            state.brightness = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
            publish();
            Settings::note(state);
            state_dirty = true;
            if (local)
            {
                snprintf(out, sizeof out, "BRIGHT %.2f", state.brightness);
                send_line(out);
            }
        }
    }
    else if (strcmp(verb, "HUE") == 0)
    {
        float v;
        if (next_float(args, v))
        {
            v = fmodf(v, 360.0f);
            if (v < 0.0f) v += 360.0f;
            state.hue_offset = v;
            publish();
            Settings::note(state);
            state_dirty = true;
            if (local)
            {
                snprintf(out, sizeof out, "HUE %.0f", state.hue_offset);
                send_line(out);
            }
        }
    }
    else if (strcmp(verb, "CYCLE") == 0)
    {
        float v;
        if (next_float(args, v))
        {
            state.cycle_period_s = v < 1.0f ? 1.0f : (v > 3600.0f ? 3600.0f : v);
            publish();
            Settings::note(state);
            state_dirty = true;
            if (local)
            {
                snprintf(out, sizeof out, "CYCLE %.1f", state.cycle_period_s);
                send_line(out);
            }
        }
    }
    else if (strcmp(verb, "NOODLE") == 0)
    {
        int v;
        if (next_int(args, v))
        {
            state.noodle_follow = v != 0;
            publish();
            Settings::note(state);
            state_dirty = true;
            if (local)
            {
                snprintf(out, sizeof out, "NOODLE %d", state.noodle_follow ? 1 : 0);
                send_line(out);
            }
        }
    }
    else if (strcmp(verb, "SENS") == 0)
    {
        // Bloom-wide microphone gain, like BRIGHT: the AP carries it in STATE.
        float v;
        if (next_float(args, v))
        {
            state.sensitivity = v < JellConfig::SENS_MIN ? JellConfig::SENS_MIN : (v > JellConfig::SENS_MAX ? JellConfig::SENS_MAX : v);
            publish();
            Settings::note(state);
            state_dirty = true;
            if (local)
            {
                snprintf(out, sizeof out, "SENS %.2f", state.sensitivity);
                send_line(out);
            }
        }
    }
    else if (strcmp(verb, "TRIM") == 0)
    {
        // TRIM <id> <factor>: one jelly's own correction on top of SENS, kept in its flash.
        // A local command (web page, button) is passed on so the addressed jelly hears it.
        char id[8];
        float v;
        if (next_word(args, id, sizeof id) && next_float(args, v))
        {
            v = v < JellConfig::TRIM_MIN ? JellConfig::TRIM_MIN : (v > JellConfig::TRIM_MAX ? JellConfig::TRIM_MAX : v);
            if (strcmp(id, my_id) == 0)
            {
                g_trim = v;
                Settings::note_trim(v);
                log("my microphone trim is now %.2f", v);
                hello_reply_due_us = time_us_64() + 100000;
            }
            else if (local || state.is_ap)
            {
                // From the web page or a button, or from an app (which can only reach the
                // AP): pass it on so the addressed jelly hears it.
                snprintf(out, sizeof out, "TRIM %s %.2f", id, v);
                send_line(out);
            }
        }
    }
    else if (strcmp(verb, "TENTACLES") == 0)
    {
        // TENTACLES <id> <count> <leds>: how many tentacles hang on one jelly and how many
        // LEDs each has, so its current estimate counts what is really there. Kept in its
        // flash; passed on like TRIM.
        char id[8];
        int count, leds;
        if (next_word(args, id, sizeof id) && next_int(args, count) && next_int(args, leds))
        {
            count = count < 0 ? 0 : (count > JellConfig::NUMBER_OF_TENTACLES ? JellConfig::NUMBER_OF_TENTACLES : count);
            leds = leds < 0 ? 0 : (leds > JellConfig::NUMBER_LEDS_IN_EACH_TENTACLE ? JellConfig::NUMBER_LEDS_IN_EACH_TENTACLE : leds);
            if (strcmp(id, my_id) == 0)
            {
                g_tentacles = count;
                g_tentacle_leds = leds;
                Settings::note_tentacles(count, leds);
                log("I count %d tentacles of %d LEDs now", count, leds);
                hello_reply_due_us = time_us_64() + 100000; // the roster shows it without waiting for the keepalive
            }
            else if (local || state.is_ap)
            {
                snprintf(out, sizeof out, "TENTACLES %s %d %d", id, count, leds);
                send_line(out);
            }
        }
    }
    else if (strcmp(verb, "BEAT") == 0)
    {
        // "BEAT <n>" carries the AP's running count, so every jelly agrees on which beat this
        // is (Relay walks on it) and a lost packet heals with the next one. Firmware before
        // 1.2.0 sends the bare word; then we count ourselves.
        if (state.is_ap)
        {
            // Only the AP ever sends BEAT, so this came from a laptop: count and pass it on.
            state.beat_count++;
            publish();
            snprintf(out, sizeof out, "BEAT %lu", (unsigned long)state.beat_count);
            send_line(out);
        }
        else
        {
            uint64_t n;
            state.beat_count = next_u64(args, n) ? (uint32_t)n : state.beat_count + 1;
            publish();
        }
    }
    else if (strcmp(verb, "TEMPO") == 0)
    {
        // TEMPO <period_us> <anchor_master_us> <conf>, from the AP, once per STATE.
        uint64_t period, anchor;
        float conf;
        if (!state.is_ap && next_u64(args, period) && next_u64(args, anchor) && next_float(args, conf)
            && period >= 200000 && period <= 3000000)
        {
            state.tempo_period_us = (uint32_t)period;
            state.tempo_anchor_master_us = (int64_t)anchor;
            state.tempo_conf = conf < 0.0f ? 0.0f : (conf > 1.0f ? 1.0f : conf);
            state.tempo_rx_local_us = time_us_64();
            publish();
        }
    }
    else if (strcmp(verb, "IDENT") == 0)
    {
        // IDENT <start> [<id>]: blink at that master time; with an id only that jelly does.
        uint64_t t;
        if (next_u64(args, t))
        {
            char id[8];
            if (!next_word(args, id, sizeof id) || strcmp(id, my_id) == 0)
                start_ident((int64_t)t);
        }
        else if (state.is_ap)
        {
            // Bare IDENT from a laptop: the AP stamps it so everyone blinks in step.
            const uint64_t start = time_us_64() + 200000; // a little ahead, so late receivers still catch the start
            snprintf(out, sizeof out, "IDENT %llu", (unsigned long long)start);
            send_line(out);
            start_ident((int64_t)start);
        }
    }
    else if (strcmp(verb, "BLINK") == 0)
    {
        // BLINK <id>: identify one jelly. The AP stamps the start and tells everyone; only
        // the addressed jelly blinks. A station passes a local request (its web page) on.
        char id[8];
        if (next_word(args, id, sizeof id))
        {
            if (state.is_ap)
            {
                const uint64_t start = time_us_64() + 200000;
                snprintf(out, sizeof out, "IDENT %llu %s", (unsigned long long)start, id);
                send_line(out);
                if (strcmp(id, my_id) == 0)
                    start_ident((int64_t)start);
            }
            else if (local)
            {
                snprintf(out, sizeof out, "BLINK %s", id);
                send_line(out);
            }
        }
    }
    else if (strcmp(verb, "STATE") == 0)
    {
        apply_state_line(args);
    }
    else if (strcmp(verb, "HELLO") == 0)
    {
        char id[8], their_role[8], ip[16], version[16];
        int slot, modes;
        if (next_word(args, id, sizeof id) && next_word(args, their_role, sizeof their_role) && next_int(args, slot))
        {
            // The last three fields are optional: firmware before 0.2 sends neither version nor modes.
            if (!next_word(args, ip, sizeof ip))
                strcpy(ip, "?");
            if (!next_word(args, version, sizeof version))
                strcpy(version, "?");
            if (!next_int(args, modes))
                modes = 0;
            if (!plain_word(ip, "."))
                strcpy(ip, "?");
            if (!plain_word(version, ".-+_"))
                strcpy(version, "?");
            float level = 0.0f, floor = 0.0f, ceil = 0.0f, trim = 0.0f; // 1.2.0 and later
            if (!(next_float(args, level) && next_float(args, floor) && next_float(args, ceil) && next_float(args, trim)))
                level = floor = ceil = trim = 0.0f;
            int tentacles = -1, tentacle_leds = -1; // 1.2.0 and later
            if (!(trim > 0.0f && next_int(args, tentacles) && next_int(args, tentacle_leds))
                || tentacles < 0 || tentacles > JellConfig::NUMBER_OF_TENTACLES
                || tentacle_leds < 0 || tentacle_leds > JellConfig::NUMBER_LEDS_IN_EACH_TENTACLE)
                tentacles = tentacle_leds = -1;

            if (state.is_ap && strcmp(id, my_id) != 0 && plain_word(id, "") && plain_word(their_role, ""))
            {
                // Stations and apps both get a colour slot; apps additionally get unicast copies
                // of everything we send, because phones can't receive broadcasts.
                const bool is_app = strcmp(their_role, "APP") == 0;
                const bool is_station = strcmp(their_role, "STA") == 0;
                roster_seen(id, is_station, is_app, ip, version, modes, level, floor, ceil, trim, tentacles, tentacle_leds);
                if (is_app && current_rx_us != 0)
                {
                    subscriber_seen(&current_from, current_from_port);
                    replay_roster_to(&current_from, current_from_port);
                }
                else if (is_station && !local)
                {
                    // Apps never hear the stations' broadcasts; pass the line on so their roster stays live.
                    send_subscribers_only(line);
                }
            }
        }
        else
        {
            // Bare HELLO: a roll call. Answer after an id-derived delay so replies don't collide.
            hello_reply_due_us = time_us_64() + (uint64_t)(id_hash % 200) * 1000 + 1;
            // From the web page: nobody else heard it yet, so ask the bloom ourselves.
            if (local)
                send_line("HELLO");
        }
    }
    else if (strcmp(verb, "SLOT") == 0)
    {
        char id[8];
        int slot;
        if (next_word(args, id, sizeof id) && next_int(args, slot) && strcmp(id, my_id) == 0 && !state.is_ap)
        {
            if (state.slot != slot)
            {
                state.slot = slot;
                publish();
                log("my colour slot is %d", slot);
            }
        }
    }
    else
    {
        log("unknown command: %s", line);
    }
}

void Net::init()
{
    pico_unique_board_id_t id;
    pico_get_unique_board_id(&id);
    snprintf(my_id, sizeof my_id, "%02x%02x", id.id[6], id.id[7]);
    id_hash = 0;
    for (uint8_t b : id.id)
        id_hash = id_hash * 31u + b;
    srand(id_hash); // otherwise every jelly sparkles in exactly the same sequence
    log("JellyFloatOS %s (%s), jelly %s, %d modes", JellConfig::VERSION, JellConfig::GIT_REV, my_id,
        (int)JellConfig::DisplayMode::Count);

    state = JellState{};
    Settings::Local local = {JellConfig::DEFAULT_TRIM, JellConfig::DEFAULT_TENTACLES, JellConfig::DEFAULT_TENTACLE_LEDS};
    if (Settings::load(state, local))
    {
        g_trim = local.trim;
        g_tentacles = local.tentacles;
        g_tentacle_leds = local.tentacle_leds;
    }
    publish();

    if (cyw43_arch_init_with_country(COUNTRY) != 0)
    {
        log("radio init failed, running without network");
        return;
    }
    radio_ok = true;
    cyw43_arch_enable_sta_mode();

    cyw43_arch_lwip_begin();
    pcb = udp_new();
    if (pcb != nullptr)
    {
        udp_bind(pcb, IP_ANY_TYPE, JellConfig::NET_PORT);
        udp_recv(pcb, on_udp_recv, nullptr);
    }
    cyw43_arch_lwip_end();
    if (pcb == nullptr)
        log("udp_new failed");

    log("this jelly is %s", my_id);
    Web::init();
    set_scanning();
}

void Net::submit_line(const char* line)
{
    // Same queue as the datagrams: both producers run in the lwIP context, one at a time.
    // That context must not print (see on_scan_result), so a drop is only counted here.
    const int next = (rx_head + 1) % RX_QUEUE_SIZE;
    if (next == rx_tail)
    {
        dropped_web_commands = dropped_web_commands + 1;
        return;
    }
    RxLine& slot = rx_queue[rx_head];
    strncpy(slot.text, line, NET_LINE_MAX - 1);
    slot.text[NET_LINE_MAX - 1] = 0;
    slot.rx_us = 0;
    ip_addr_set_zero(&slot.from);
    slot.from_port = 0;
    slot.local = true;
    rx_head = next;
}

size_t Net::write_status_json(char* buf, size_t n)
{
    // Read from the lwIP context while poll() may be writing: every field is small and a
    // stale value is shown for a tenth of a second at most, so no lock is taken.
    const uint64_t now = time_us_64();
    const int64_t master_us = (int64_t)now + state.time_offset_us;
    const char* role_name = ::role == Net::Role::AccessPoint ? "AP"
                          : ::role == Net::Role::Station ? "STA"
                          : ::role == Net::Role::Joining ? "joining" : "scanning";
    size_t i = 0;
    auto put = [&](const char* fmt, auto... args)
    {
        if (i >= n) return;
        const int w = snprintf(buf + i, n - i, fmt, args...);
        if (w > 0) i += (size_t)w < n - i ? (size_t)w : n - i - 1;
    };
    auto str = [&](const char* s)
    {
        if (i < n) i += (size_t)json_string(buf + i, n - i, s);
    };

    put("{\"id\":"); str(my_id);
    put(",\"role\":\"%s\",\"ip\":\"%s\",\"version\":", role_name, my_ip()); str(JellConfig::VERSION);
    put(",\"rev\":"); str(JellConfig::GIT_REV);
    put(",\"variant\":"); str(JellConfig::VARIANT);
    put(",\"ota\":%s", OTA::capable() ? "true" : "false");
    put(",\"modes\":%d,\"mode\":%d,\"shown\":%d,\"bright\":%.2f,\"hue\":%.0f,\"cycle\":%.1f,\"slot\":%d",
        (int)JellConfig::DisplayMode::Count, (int)state.mode, (int)effective_mode(state, master_us),
        state.brightness, state.hue_offset, state.cycle_period_s, state.slot);
    put(",\"noodleFollow\":%s", state.noodle_follow ? "true" : "false");
    put(",\"sens\":%.2f,\"trim\":%.2f,\"floor\":%.0f,\"ceil\":%.0f", state.sensitivity, g_trim, g_local_floor, g_local_ceiling);
    put(",\"fitted\":%d,\"fittedLeds\":%d", (int)g_tentacles, (int)g_tentacle_leds);
    put(",\"level\":%.2f,\"ident\":%s,\"uptime\":%lu", g_local_level,
        state.ident_start_master_us != 0 ? "true" : "false", (unsigned long)(now / 1000000));
    put(",\"ring\":%d,\"tentacles\":%d,\"tentacleLeds\":%d,\"noodles\":%d",
        JellConfig::NUMBER_LEDS_IN_RING, JellConfig::NUMBER_OF_TENTACLES,
        JellConfig::NUMBER_LEDS_IN_EACH_TENTACLE, JellConfig::NUMBER_OF_NOODLES);
    put(",");
    if (i < n) i += FindMy::write_json(buf + i, n - i);
    put(",\"roster\":[");
    bool first = true;
    for (int k = 0; k < roster_count && k < JellConfig::NET_MAX_JELLIES; k++)
    {
        const Member& m = roster[k];
        const uint64_t age_us = now > m.last_seen_us ? now - m.last_seen_us : 0;
        if (age_us > (uint64_t)JellConfig::NET_MEMBER_TIMEOUT_MS * 1000)
            continue;
        put(first ? "{\"id\":" : ",{\"id\":"); str(m.id);
        put(",\"role\":\"%s\",\"slot\":%d,\"ip\":", m.is_app ? "APP" : "STA", m.slot); str(m.ip);
        put(",\"version\":"); str(m.version);
        put(",\"modes\":%d,\"age\":%lu", m.modes, (unsigned long)(age_us / 1000000));
        if (m.trim > 0.0f)
            put(",\"level\":%.2f,\"floor\":%.0f,\"ceil\":%.0f,\"trim\":%.2f", m.level, m.floor, m.ceil, m.trim);
        if (m.tentacles >= 0)
            put(",\"fitted\":%d,\"fittedLeds\":%d", m.tentacles, m.tentacle_leds);
        put("}");
        first = false;
    }
    put("]}");
    return i;
}

void Net::poll()
{
    if (!radio_ok)
        return;

    const uint64_t now = time_us_64();

    if (dropped_web_commands != reported_drops)
    {
        log("queue full, dropped %lu web command(s)", (unsigned long)(dropped_web_commands - reported_drops));
        reported_drops = dropped_web_commands;
    }
    if (dropped_datagrams != reported_datagram_drops)
    {
        log("queue full, dropped %lu datagram(s)", (unsigned long)(dropped_datagrams - reported_datagram_drops));
        reported_datagram_drops = dropped_datagrams;
    }

    // Received lines first, so a command never waits on the state machine below.
    while (rx_tail != rx_head)
    {
        RxLine copy = rx_queue[rx_tail];
        rx_tail = (rx_tail + 1) % RX_QUEUE_SIZE;
        current_rx_us = copy.rx_us;
        current_from = copy.from;
        current_from_port = copy.from_port;
        handle_line(copy.text, copy.local);
        current_rx_us = 0;
    }

    // What the microphone hears, for comparing jellies on their consoles: the level and its
    // calibration (raw counts), the gain in use, and the three bands.
    if (now >= next_mic_log_us)
    {
        next_mic_log_us = now + 30000000ull;
        log("mic: level %.2f floor %.0f ceil %.0f gain %.2f bass %.2f mid %.2f treble %.2f",
            g_local_level, g_local_floor, g_local_ceiling, state.sensitivity * g_trim,
            g_local_bass, g_local_mid, g_local_treble);
        // Tempo: our own tracker against the AP's (stations), and which one the modes use.
        const float own_period = g_local_tempo_period_s;
        if (state.tempo_period_us != 0)
        {
            // `now` was taken before this poll handled its lines; a TEMPO among them is newer.
            const uint64_t t = time_us_64();
            const float age_s = t > state.tempo_rx_local_us ? (float)(t - state.tempo_rx_local_us) * 1e-6f : 0.0f;
            log("tempo: own %.0f bpm conf %.2f, AP's %.0f bpm conf %.2f (%.1f s old), using %s",
                own_period > 0.0f ? 60.0f / own_period : 0.0f, g_local_conf,
                6e7f / (float)state.tempo_period_us, state.tempo_conf, age_s,
                state.tempo_conf > g_local_conf ? "the AP's" : "our own");
        }
        else
        {
            log("tempo: own %.0f bpm conf %.2f, no tempo from an AP",
                own_period > 0.0f ? 60.0f / own_period : 0.0f, g_local_conf);
        }
    }

    // Beats from our own microphone count whenever we are not following an AP (as the AP,
    // or alone during an election): Relay walks on the count, and the AP announces each one.
    if (!state.follow_network_beats && g_local_beat_count != last_local_beats)
    {
        state.beat_count += g_local_beat_count - last_local_beats;
        last_local_beats = g_local_beat_count;
        publish();
        if (::role == Role::AccessPoint)
        {
            char line[NET_LINE_MAX];
            snprintf(line, sizeof line, "BEAT %lu", (unsigned long)state.beat_count);
            send_line(line);
        }
    }

    switch (::role) // the variable; unqualified `role` here is the accessor Net::role()
    {
    case Role::Scanning:
        if (found_unlogged)
        {
            found_unlogged = false;
            log("found %s (rssi %d)", JellConfig::WIFI_SSID, found_rssi);
        }
        if (ssid_seen)
        {
            set_joining();
        }
        else if (final_scan)
        {
            // One complete sweep after the waiting time, started fresh, must find nothing.
            if (!final_scan_started)
            {
                // A scan the chip never finishes must not hold the election up for good:
                // without the stuck check a lone jelly could sit here forever, never AP.
                if (!cyw43_wifi_scan_active(&cyw43_state) || scan_stuck(now))
                {
                    if (cyw43_wifi_scan_active(&cyw43_state))
                        log("scan did not finish in %lu ms, starting the last one anyway", (unsigned long)JellConfig::NET_SCAN_STUCK_MS);
                    // Only a scan that really started counts as the last listen, unless no
                    // scan would start for a whole stuck period: then the chip is not going to
                    // listen, and the branch below makes this jelly the AP.
                    const bool gave_up = now > final_scan_since_us
                        && now - final_scan_since_us > (uint64_t)JellConfig::NET_SCAN_STUCK_MS * 1000;
                    if (start_scan() || gave_up)
                        final_scan_started = true;
                }
            }
            else if (!cyw43_wifi_scan_active(&cyw43_state) || scan_stuck(now))
            {
                if (cyw43_wifi_scan_active(&cyw43_state))
                    log("final scan did not finish in %lu ms, becoming AP anyway", (unsigned long)JellConfig::NET_SCAN_STUCK_MS);
                become_ap();
            }
        }
        else if (now >= scan_deadline_us)
        {
            log("waiting time over, one last listen before becoming AP");
            final_scan = true;
            final_scan_since_us = now;
        }
        else if (!cyw43_wifi_scan_active(&cyw43_state) || scan_stuck(now))
        {
            if (cyw43_wifi_scan_active(&cyw43_state))
                log("scan did not finish in %lu ms, starting another", (unsigned long)JellConfig::NET_SCAN_STUCK_MS);
            start_scan();
        }
        break;

    case Role::Joining:
        {
            const int status = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
            if (status == CYW43_LINK_UP)
                set_station();
            else if (status < 0 || now >= join_deadline_us)
            {
                char why[24];
                snprintf(why, sizeof why, status < 0 ? "status %d" : "timeout, status %d", status);
                join_failed(why);
            }
            break;
        }

    case Role::Station:
        {
            const int status = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
            if (status != CYW43_LINK_UP)
            {
                log("link down (status %d), keeping last state, new election", status);
                lost_ap();
                break;
            }

            // The AP sends STATE every second. Six missed in a row means it is gone or
            // rebooting even while the link still says up: better to look for it now than
            // to sit on a dead network. If it is back, the scan finds it within seconds.
            // last_state_rx_us is stamped while handling the queued lines above, i.e. after
            // `now` was taken: only a genuinely older stamp counts, or the difference wraps.
            if (last_state_rx_us != 0 && now > last_state_rx_us
                && now - last_state_rx_us > (uint64_t)JellConfig::NET_AP_SILENT_MS * 1000)
            {
                log("no STATE from the AP for %lu ms, new election", (unsigned long)((now - last_state_rx_us) / 1000));
                lost_ap();
                break;
            }

            // Ask for a colour slot until we have one, then say hello now and then so the
            // AP's roster (and the apps' view of it) knows we are still here.
            if (now >= next_hello_us)
            {
                send_hello();
                const uint32_t gap_ms = state.slot < 0 ? JellConfig::NET_HELLO_RETRY_MS : JellConfig::NET_HELLO_KEEPALIVE_MS;
                next_hello_us = now + (uint64_t)gap_ms * 1000;
            }
            break;
        }

    case Role::AccessPoint:
        log_dhcp_lease();
        if (rival_seen)
        {
            uint8_t rival[6];
            memcpy(rival, rival_bssid, 6);
            rival_seen = false;
            if (memcmp(ap_mac, rival, 6) < 0)
            {
                step_down(rival);
                break;
            }
            log("second AP %02x:%02x:%02x:%02x:%02x:%02x on %s; ours compares higher, it should join us",
                rival[0], rival[1], rival[2], rival[3], rival[4], rival[5], JellConfig::WIFI_SSID);
        }
        if (ap_scan_running && (!cyw43_wifi_scan_active(&cyw43_state) || scan_stuck(now)))
        {
            ap_scan_running = false;
            log("AP scan done: %lu networks, %lu named %s (the chip hides our own)",
                (unsigned long)scan_results, (unsigned long)scan_ours, JellConfig::WIFI_SSID);
        }

        // Self-check: an AP whose broadcasts keep failing, or whose interface reports the
        // link down, restarts the interface; if that does not help either, the watchdog
        // takes the whole jelly down and up again. Its stations rejoin on their own.
        if (now >= next_ap_check_us)
        {
            next_ap_check_us = now + (uint64_t)JellConfig::NET_AP_CHECK_MS * 1000;
            const bool link_down = !netif_is_link_up(&cyw43_state.netif[CYW43_ITF_AP]);
            if (link_down || send_fail_streak >= JellConfig::NET_AP_SEND_FAIL_MAX)
            {
                ap_restarts++;
                if (ap_restarts >= 2)
                {
                    log("AP interface still dead after a restart, rebooting");
                    watchdog_hw->scratch[0] = JellConfig::WATCHDOG_REASON_AP_DEAD;
                    sleep_ms(50);
                    watchdog_reboot(0, 0, 0);
                }
                log("AP interface %s (%d sends failed in a row), restarting it",
                    link_down ? "link down" : "not sending", send_fail_streak);
                restart_ap_interface();
                break;
            }
        }

        if (JellConfig::NET_AP_SCAN_PERIOD_MS != 0 && now >= next_ap_scan_us && !cyw43_wifi_scan_active(&cyw43_state))
        {
            next_ap_scan_us = now + (uint64_t)JellConfig::NET_AP_SCAN_PERIOD_MS * 1000;
            scan_results = 0;
            scan_ours = 0;
            ap_scan_running = true;
            start_scan();
        }

        if (now >= next_state_us
            || (state_dirty && now - last_state_sent_us >= (uint64_t)JellConfig::NET_STATE_MIN_GAP_MS * 1000))
        {
            send_state();
        }

        // Fresh timestamp: `now` was taken before the receive queue was drained, and a
        // subscriber registered in this very poll would otherwise expire on the spot.
        expire_subscribers(time_us_64());

        // Microphone level for the apps' virtual jellies, only while someone listens and
        // only when it changed noticeably.
        if (any_subscriber() && now >= next_level_us)
        {
            next_level_us = now + (uint64_t)JellConfig::NET_LEVEL_PERIOD_MS * 1000;
            const float level = g_local_level;
            if (fabsf(level - last_level_sent) >= 0.01f)
            {
                last_level_sent = level;
                char line[NET_LINE_MAX];
                snprintf(line, sizeof line, "LEVEL %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f",
                         level, g_local_bass, g_local_mid, g_local_melody, g_local_treble,
                         g_local_rise, g_local_quiet, g_local_phase, g_local_conf);
                send_subscribers_only(line);
            }
        }
        break;
    }

    if (hello_reply_due_us != 0 && now >= hello_reply_due_us)
    {
        hello_reply_due_us = 0;
        send_hello();
    }

    if (state.ident_start_master_us != 0 && now >= ident_clear_us)
    {
        state.ident_start_master_us = 0;
        publish();
    }

    update_led(now);
}

#include "jell_web.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "pico/cyw43_arch.h"
#include "lwip/apps/httpd.h"
#include "lwip/apps/fs.h"
#include "lwip/pbuf.h"
#include "pico/time.h"

#include "jell_canvas.hpp"
#include "jell_net.hpp"
#include "jell_findmy.hpp"
#include "jell_ota.hpp"

extern Canvas canvas; // the frame buffer core 1 draws into, see JellyFloatOS.cpp

namespace
{
    constexpr size_t STATE_JSON_MAX = 3072; // 16 roster entries and the header fit with room to spare
    constexpr size_t SMALL_JSON_MAX = 320;  // /api/ota.json, /api/findmy.json
    constexpr size_t CMD_MAX = 64;          // commands are short; network lines may be longer (NET_LINE_MAX)
    constexpr size_t BEGIN_MAX = 160;       // "<size> <128 hex digits>" for /api/ota/begin
    constexpr int POST_SLOTS = 4;           // concurrent POSTs; the page sends one at a time
    // A POST whose connection died without httpd telling us (a reset) frees its slot after this.
    constexpr uint64_t POST_STALE_US = 10000000;

    enum class PostKind : uint8_t { Cmd, FindMy, OtaBegin, OtaChunk, OtaFinish };

    // One command being received. httpd hands us the body in pieces.
    struct PostState
    {
        void* connection = nullptr;
        PostKind kind = PostKind::Cmd;
        char line[BEGIN_MAX];
        size_t len = 0;
        size_t max = CMD_MAX;
        size_t expected = 0;  // Content-Length; a body that ends short was cut off
        size_t received = 0;  // bytes that arrived, kept or not
        uint64_t since_us = 0;
    };
    PostState posts[POST_SLOTS];

    // An update chunk: 4-byte offset, then the data. One at a time; the app waits for each.
    uint8_t ota_buf[4 + OTA::CHUNK];
    size_t ota_len = 0;
    void* ota_connection = nullptr;

    PostState* post_for(void* connection)
    {
        for (PostState& p : posts)
            if (p.connection == connection)
                return &p;
        return nullptr;
    }

    void release(PostState& p)
    {
        if (p.kind == PostKind::OtaChunk && ota_connection == p.connection)
            ota_connection = nullptr;
        p.connection = nullptr;
    }

    // ---- response buffers
    // The generated files come from fixed buffers, not malloc: these callbacks run in lwIP's
    // interrupt, and malloc takes a lock the main loop may be holding (mbedtls allocates all
    // through a signature check), which would hang core 0 for good. httpd sends the data
    // without copying it, so each buffer stays taken until httpd closes the file, and free
    // buffers are handed out in turn rather than the same one again at once.
    template <size_t SIZE, int COUNT>
    struct Pool
    {
        char buf[COUNT][SIZE];
        bool used[COUNT] = {};
        int next = 0;

        char* take()
        {
            for (int k = 0; k < COUNT; k++)
            {
                const int i = (next + k) % COUNT;
                if (!used[i])
                {
                    used[i] = true;
                    next = (i + 1) % COUNT;
                    return buf[i];
                }
            }
            return nullptr;
        }
        bool give_back(const char* p)
        {
            for (int i = 0; i < COUNT; i++)
                if (p == buf[i])
                {
                    used[i] = false;
                    return true;
                }
            return false;
        }
    };
    Pool<STATE_JSON_MAX, 3> state_pool;
    Pool<Canvas::FRAME_BYTES, 3> frame_pool;
    Pool<SMALL_JSON_MAX, 6> small_pool;

    // Every buffer in use: say so instead of a 404, which would read as "no such page".
    const char BUSY[] = "HTTP/1.0 503 Service Unavailable\r\nContent-Length: 0\r\nRetry-After: 1\r\n\r\n";

    bool serve(fs_file* file, const char* buf, size_t len)
    {
        file->data = buf;
        file->len = (int)len;
        file->index = (int)len;
        // No headers of our own: httpd builds them from the extension (.json, .bin, .txt),
        // and HEADER_PERSISTENT makes it add Content-Length so the connection can stay open.
        file->flags = FS_FILE_FLAGS_HEADER_PERSISTENT;
        return true;
    }

    int serve_busy(fs_file* file)
    {
        file->data = BUSY;
        file->len = (int)(sizeof BUSY - 1);
        file->index = file->len;
        file->flags = FS_FILE_FLAGS_HEADER_INCLUDED;
        return 1;
    }
}

// ---------------------------------------------------------------------- custom files
// Called by httpd (lwIP context, core 0) for every request before the files in flash.

extern "C" int fs_open_custom(fs_file* file, const char* name)
{
    if (strcmp(name, "/api/state.json") == 0)
    {
        char* buf = state_pool.take();
        if (buf == nullptr)
            return serve_busy(file);
        const size_t n = Net::write_status_json(buf, STATE_JSON_MAX);
        return serve(file, buf, n);
    }

    if (strcmp(name, "/api/frame.bin") == 0)
    {
        char* buf = frame_pool.take();
        if (buf == nullptr)
            return serve_busy(file);
        canvas.copy_frame((uint8_t*)buf);
        return serve(file, buf, Canvas::FRAME_BYTES);
    }

    if (strcmp(name, "/api/ota.json") == 0)
    {
        char* buf = small_pool.take();
        if (buf == nullptr)
            return serve_busy(file);
        const size_t n = OTA::write_json(buf, SMALL_JSON_MAX);
        return serve(file, buf, n);
    }

    if (strcmp(name, "/api/findmy.json") == 0)
    {
        char* buf = small_pool.take();
        if (buf == nullptr)
            return serve_busy(file);
        const size_t n = FindMy::write_result_json(buf, SMALL_JSON_MAX);
        return serve(file, buf, n);
    }
    if (strcmp(name, "/api/ok.json") == 0)
    {
        static const char ok[] = "{\"ok\":true}";
        return serve(file, ok, sizeof ok - 1);
    }

    if (strcmp(name, "/400.txt") == 0)
    {
        static const char bad[] = "bad request";
        return serve(file, bad, sizeof bad - 1);
    }

    return 0; // not ours: httpd looks in the flash file system next
}

extern "C" void fs_close_custom(fs_file* file)
{
    // Constant answers belong to no pool; give_back simply finds nothing for them.
    const char* data = file->data;
    if (!state_pool.give_back(data) && !frame_pool.give_back(data))
        small_pool.give_back(data);
    file->data = nullptr;
}

extern "C" int fs_read_custom(fs_file*, char*, int)
{
    return FS_READ_EOF; // everything is in file->data already
}

// ---------------------------------------------------------------------- POST /api/cmd

extern "C" err_t httpd_post_begin(void* connection, const char* uri, const char*, u16_t, int content_len,
                                  char* response_uri, u16_t response_uri_len, u8_t*)
{
    PostKind kind;
    size_t max = CMD_MAX;
    if (strcmp(uri, "/api/cmd") == 0) kind = PostKind::Cmd;
    else if (strcmp(uri, "/api/findmy") == 0) kind = PostKind::FindMy;
    else if (strcmp(uri, "/api/ota/begin") == 0) { kind = PostKind::OtaBegin; max = BEGIN_MAX; }
    else if (strcmp(uri, "/api/ota/chunk") == 0) { kind = PostKind::OtaChunk; max = sizeof ota_buf + 1; }
    else if (strcmp(uri, "/api/ota/finish") == 0) kind = PostKind::OtaFinish;
    else
    {
        snprintf(response_uri, response_uri_len, "/400.txt");
        return ERR_VAL;
    }
    if (content_len < 0 || content_len >= (int)max)
    {
        snprintf(response_uri, response_uri_len, "/400.txt");
        return ERR_VAL;
    }
    // httpd reuses the memory of a closed connection for the next one. A connection that was
    // reset never reached httpd_post_finished, so its slot may still name this address: drop
    // it, and any slot nobody has finished for a while.
    const uint64_t now = time_us_64();
    for (PostState& stale : posts)
        if (stale.connection != nullptr && (stale.connection == connection || now - stale.since_us > POST_STALE_US))
            release(stale);
    if (kind == PostKind::OtaChunk)
    {
        if (ota_connection != nullptr)
        {
            snprintf(response_uri, response_uri_len, "/api/ota.json");
            return ERR_INPROGRESS;
        }
        ota_connection = connection;
        ota_len = 0;
    }
    PostState* p = post_for(nullptr);
    if (p == nullptr)
    {
        if (kind == PostKind::OtaChunk) ota_connection = nullptr;
        snprintf(response_uri, response_uri_len, "/400.txt");
        return ERR_MEM;
    }
    p->connection = connection;
    p->kind = kind;
    p->len = 0;
    p->max = max;
    p->expected = (size_t)content_len;
    p->received = 0;
    p->since_us = now;
    return ERR_OK;
}

extern "C" err_t httpd_post_receive_data(void* connection, pbuf* q)
{
    PostState* p = post_for(connection);
    if (p != nullptr)
        p->received += q->tot_len;
    if (p != nullptr && p->kind == PostKind::OtaChunk)
    {
        const size_t room = sizeof ota_buf - ota_len;
        const u16_t n = pbuf_copy_partial(q, ota_buf + ota_len, (u16_t)(room < q->tot_len ? room : q->tot_len), 0);
        ota_len += n;
    }
    else if (p != nullptr)
    {
        const size_t room = p->max - 1 - p->len;
        const u16_t n = pbuf_copy_partial(q, p->line + p->len, (u16_t)(room < q->tot_len ? room : q->tot_len), 0);
        p->len += n;
    }
    pbuf_free(q);
    return ERR_OK;
}

extern "C" void httpd_post_finished(void* connection, char* response_uri, u16_t response_uri_len)
{
    PostState* p = post_for(connection);
    if (p == nullptr)
    {
        snprintf(response_uri, response_uri_len, "/400.txt");
        return;
    }
    const bool complete = p->received == p->expected;
    release(*p);

    // httpd also calls this when the client went away mid-body. Then nothing happens: a
    // partial chunk must not be written, nor half a command run.
    if (!complete)
    {
        snprintf(response_uri, response_uri_len, "/400.txt");
        return;
    }

    // Over-the-air update: every answer is the update status, refused or not.
    if (p->kind == PostKind::OtaChunk)
    {
        if (ota_len > 4 && ota_len == p->expected)
        {
            uint32_t offset;
            memcpy(&offset, ota_buf, 4); // little-endian, like the chip
            OTA::chunk(offset, ota_buf + 4, (uint32_t)(ota_len - 4));
        }
        snprintf(response_uri, response_uri_len, "/api/ota.json");
        return;
    }
    if (p->kind == PostKind::OtaFinish)
    {
        OTA::finish();
        snprintf(response_uri, response_uri_len, "/api/ota.json");
        return;
    }

    p->line[p->len] = 0;
    for (char* c = p->line; *c; ++c)
        if (*c == '\r' || *c == '\n')
        {
            *c = 0;
            break;
        }
    if (p->kind == PostKind::OtaBegin)
    {
        OTA::begin(p->line);
        snprintf(response_uri, response_uri_len, "/api/ota.json");
        return;
    }

    if (p->line[0] == 0)
    {
        snprintf(response_uri, response_uri_len, "/400.txt");
        return;
    }
    if (p->kind == PostKind::FindMy)
    {
        FindMy::provision(p->line); // validated here, written in the next poll()
        snprintf(response_uri, response_uri_len, "/api/findmy.json");
        return;
    }
    Net::submit_line(p->line); // handled in the next poll(), on the core-0 main loop
    snprintf(response_uri, response_uri_len, "/api/ok.json");
}

// ---------------------------------------------------------------------- init

void Web::init()
{
    cyw43_arch_lwip_begin();
    httpd_init();
    cyw43_arch_lwip_end();
}

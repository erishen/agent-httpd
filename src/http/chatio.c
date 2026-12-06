/* SSE transport primitives — see chatio.h. Extracted from llm.c so the
 * agent loop and future chat modules can emit events without owning the
 * socket protocol. */

#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <stdio.h>

#include "chatio.h"
#include "minijson.h"

const char CHAT_SSE_HEAD[] =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: text/event-stream\r\n"
    "Cache-Control: no-cache\r\n"
    /* Tell reverse proxies (nginx :18081) not to buffer the stream — without
     * this a buffered proxy would swallow every event until the connection
     * closed, defeating the live token typing. */
    "X-Accel-Buffering: no\r\n"
    "Connection: close\r\n"
    "\r\n";

int net_write_all(int fd, const char *buf, size_t n) {
    size_t off = 0;
    while (off < n) {
        /* write(), not send(): the stdio transport writes the same SSE frames
         * to a pipe, and send() fails with ENOTSOCK on anything that is not a
         * socket. For a socket, write() is what send(fd, ..., 0) does. */
        ssize_t w = write(fd, buf + off, n - off);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        off += (size_t)w;
    }
    return 0;
}

void sse_event(ChatOut *out, const char *type, const char *data) {
    sbuf b = {0};
    char seqbuf[24];
    snprintf(seqbuf, sizeof seqbuf, "%d", out->seq);
    sb_str(&b, "id: ");
    sb_str(&b, seqbuf);
    sb_str(&b, "\ndata: {\"t\":\"");
    sb_str(&b, type);
    sb_str(&b, "\"");
    if (data) {
        sb_str(&b, ",\"d\":");
        sb_json_str(&b, data);
    }
    sb_str(&b, "}\n\n");
    if (!b.oom) {
        /* Resume log is authoritative: write every event even after the
         * browser socket is gone, so a reconnect can replay the missing tail. */
        if (out->log_fd >= 0) {
            if (net_write_all(out->log_fd, b.p, b.len) != 0) {
                close(out->log_fd);
                out->log_fd = -1;
                if (out->client_gone) out->ok = 0;
            }
        }
        if (out->ok && !out->client_gone) {
            if (net_write_all(out->fd, b.p, b.len) == 0) {
                out->bytes += (int)b.len;
            } else {
                out->client_gone = 1;
            }
        }
        /* No log means the event is unrecoverable: stop the agent instead of
         * generating into a void (the old code kept ok=1 here). */
        if (out->client_gone && out->log_fd < 0) out->ok = 0;
        out->seq++;
    }
    /* session capture: mirror content deltas into the transcript buffer */
    if (!b.oom && data && strcmp(type, "delta") == 0 && out->cap_on) {
        sb_str(&out->cap, data);
    }
    free(b.p);
}

void sse_heartbeat(ChatOut *out) {
    static const char beat[] = ":\n\n";
    if (!out->ok || out->client_gone) return;
    if (net_write_all(out->fd, beat, sizeof beat - 1) == 0) {
        out->bytes += (int)(sizeof beat - 1);
    } else {
        out->client_gone = 1;
    }
}

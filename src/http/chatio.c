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

/* A single answer should never be able to fill /tmp. 8 MiB is far above a
 * normal chat turn, but bounds one runaway tool output or repeated retries. */
#define CHAT_LOG_MAX_BYTES (8u * 1024u * 1024u)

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

/* Explicit stop is different from a dropped browser socket: the client knows
 * the stream id and asks the gateway to abandon it. A marker file keeps the
 * cancel decision lock-free across request threads; the active SSE thread
 * checks it every few events (and on heartbeat), closes its journal and
 * flips ok so the agent loop stops instead of burning tokens into a log
 * nobody will resume. The marker is left for replay to answer "canceled"
 * until chat_cleanup_logs() expires it. */
static int chat_canceled(ChatOut *out) {
    if (!out->cancel_path[0] || access(out->cancel_path, F_OK) != 0) return 0;
    if (out->log_fd >= 0) {
        close(out->log_fd);
        out->log_fd = -1;
    }
    if (out->log_path[0]) unlink(out->log_path);
    out->ok = 0;
    out->client_gone = 1;
    return 1;
}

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
    /* Cancellation is checked every four events and always before a
     * terminal frame: cheap enough for per-token deltas, but a stop must
     * never let the final done/error slip into the journal. */
    int check_cancel = ((out->seq & 3) == 0 ||
                        strcmp(type, "done") == 0 ||
                        strcmp(type, "error") == 0);
    if (check_cancel && chat_canceled(out)) return;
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
        /* Cap the journal before appending: once it is too large, drop the
         * journal and let the live stream finish. A reconnect then gets
         * "stream expired", but a runaway answer cannot exhaust the disk. */
        if (out->log_fd >= 0 &&
            out->log_bytes + b.len > CHAT_LOG_MAX_BYTES) {
            close(out->log_fd);
            out->log_fd = -1;
            if (out->client_gone) out->ok = 0;
        }
        /* Resume log is authoritative: write every event even after the
         * browser socket is gone, so a reconnect can replay the missing tail. */
        if (out->log_fd >= 0) {
            if (net_write_all(out->log_fd, b.p, b.len) != 0) {
                close(out->log_fd);
                out->log_fd = -1;
                if (out->client_gone) out->ok = 0;
            } else {
                out->log_bytes += b.len;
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
    } else {
        out->ok = 0;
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
    if (chat_canceled(out)) return;
    if (net_write_all(out->fd, beat, sizeof beat - 1) == 0) {
        out->bytes += (int)(sizeof beat - 1);
    } else {
        out->client_gone = 1;
    }
}

/* Body-tail streaming: push the part of a dynamic response body that did not
 * fit beside the header block in MAX_RESPONSE_SIZE.
 *
 * build_response() copies at most MAX_RESPONSE_SIZE-1 bytes of a body into
 * the caller's raw buffer and returns how much it copied. The remainder is
 * NOT lost data: Content-Length already names the whole body, so the caller
 * has to send the tail itself. Before commit 1708ce2 neither handle_client()
 * nor fast_serve() did, and every dynamic response over ~256KB went out with
 * an honest Content-Length and a silently truncated body (a 14.5MB asset
 * arrived as 256KB; a JSON API answer failed to parse at the cut).
 *
 * The loop lived twice, once per caller, with two different stalls
 * policies, so there was no single place to test or to fix. It is one
 * function now:
 *   wait_ms <= 0  blocking socket (worker thread path, http.c): a short
 *                 send retries, EAGAIN is not expected and is treated as an
 *                 error so the connection closes instead of spinning.
 *   wait_ms  > 0  non-blocking socket (event loop, event.c): EAGAIN means
 *                 "come back when the client drains", bounded by wait_ms.
 *
 * Returns the offset actually delivered (== len on success). A short return
 * means the peer stalled or died; the caller must then close the connection,
 * because the bytes promised by Content-Length are already gone.
 */
#include <errno.h>
#include <poll.h>
#include <unistd.h>
#include <sys/socket.h>

#include "httpd.h"

/* Smallest chunk that still makes progress; keeps a pathological client from
 * turning one send() into an unbounded syscall. */
#define BODY_TAIL_CHUNK (1 << 20)

size_t stream_body_tail(int client_fd, const char *body, size_t body_length,
                        size_t from, int wait_ms) {
    if (!body || body_length == 0 || from >= body_length) return from;

    size_t off = from;
    while (off < body_length) {
        size_t want = body_length - off;
        if (want > BODY_TAIL_CHUNK) want = BODY_TAIL_CHUNK;
        ssize_t w = send(client_fd, body + off, want, 0);
        if (w > 0) {
            off += (size_t)w;
            continue;
        }
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (wait_ms <= 0) return off;
            struct pollfd pfd;
            pfd.fd = client_fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            if (poll(&pfd, 1, wait_ms) <= 0) return off;
            continue;
        }
        return off; /* w == 0 or a hard error: peer is gone */
    }
    return off;
}

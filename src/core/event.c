/* Master event loop for the fast path.
 *
 * Model: one non-blocking process accepts and serves only what completes
 * without blocking — static files from the docroot, redirects, 304s, error
 * pages, the SPA fallback, /health. Everything a handler can make slow goes
 * to the prefork worker pool over SCM_RIGHTS: CGI, the native chat SSE
 * route, the /react FastCGI relay, any request with a body, and *every
 * registered dynamic route* — a route handler may reach an upstream API,
 * the disk or a model, and running one inline would stall this loop for
 * the whole process, static assets included.
 *
 * The request header is inspected with recv(MSG_PEEK): nothing is consumed
 * until the loop decides. A slow request therefore arrives at its worker
 * with the header bytes still in the kernel buffer — handle_client() reads
 * it exactly as if it had accepted the connection itself. kqueue(macOS) /
 * epoll(Linux) provide readiness notifications. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

#if defined(__linux__)
#include <sys/epoll.h>
#include <sys/sendfile.h> /* sendfile(2) for the loop-side file stream */
#else
#include <sys/event.h>
/* sendfile() is declared by <sys/socket.h> on macOS. */
#endif

#include "internal.h"
#include "metrics.h"
#include "llm.h"
#include "skills.h"
#include "tools.h"
#include "mcp.h"
#include "router.h"

#define EVENT_MAX_CONN 1024
#define EVENT_EV_BATCH 64
/* How long a fast-path response may wait for socket room before the client is
 * considered stalled (the loop socket is non-blocking: EAGAIN means "later"). */
#define FAST_SEND_WAIT_MS 5000
/* How long a connection may sit on the slow queue waiting for a free worker.
 * Without a bound, a burst that saturates the pool parks every later request
 * behind jobs that can legitimately run for minutes (LLM calls, diagnose),
 * and the client sees a hang instead of a retryable answer. Past this limit
 * the request is answered 503 + Retry-After and the connection is closed. */
#define SLOW_QUEUE_WAIT_SECONDS 5
/* How long a file stream may go without making progress on the socket. A
 * stalled reader is not an error (EAGAIN just means "later"), but the fd has
 * to come back eventually, so the deadline timer reaps a stream that has not
 * moved a byte in this long. */
#define STREAM_IDLE_TIMEOUT_SECONDS 300

typedef struct {
    int fd;
    int eof;
} LoopEvent;

typedef enum {
    S_READ_HEADER,   /* peek the request header, then classify */
    S_WRITE_STREAM,  /* headers sent; pumping a file body as the socket drains */
    S_SLOW_PENDING,  /* classified slow; waiting for a free worker */
} ConnState;

typedef struct {
    int fd;
    ConnState state;
    struct sockaddr_storage peer; /* client address (IPv4 or IPv6) */
    socklen_t peer_len;
    char ip_str[INET6_ADDRSTRLEN];
    time_t deadline;             /* header/idle timeout */
    long long queued_ms;         /* monotonic stamp when parked on the slow queue */
    /* Loop-side file stream (S_WRITE_STREAM). A body larger than the in-buffer
     * limit used to be handed to a worker, where one sendfile() held a whole
     * pool slot for the duration of the transfer - a 400KB bundle cost a
     * worker as long as a stalled client kept reading. Now the master sends
     * it with sendfile(2) and simply waits for the next writable event, so a
     * download never competes with the API for pool capacity. */
    int sfd;          /* open file, -1 when not streaming */
    off_t s_off;      /* next byte to read from the file */
    size_t s_left;    /* bytes still to send */
    size_t s_sent;    /* bytes actually on the wire (access-log accounting) */
    int s_status;     /* status code for the log line */
    int s_keep;       /* keep-alive already advertised in the headers */
    int s_temp;       /* unlink s_path when the response is over */
    char *s_path;     /* owned copy of the streamed path */
    HttpRequest *s_req; /* owned copy, the log needs method/path/UA */
    int served;                  /* requests served on this connection */
    int in_use;
} Conn;

static Conn g_conns[EVENT_MAX_CONN];
static Conn *g_slow_queue[EVENT_MAX_CONN];
static int g_slow_head = 0;
static int g_slow_tail = 0;
static int g_slow_count = 0;     /* live entries in the ring (depth gauge source) */
static int g_kq = -1;            /* kqueue() or epoll() fd */

/* Monotonic milliseconds, for queue-wait accounting only (time() is far too
 * coarse at these scales: a healthy wait is single-digit ms). */
static long long mono_ms(void) {
    struct timespec ts;
#if defined(CLOCK_MONOTONIC)
    clock_gettime(CLOCK_MONOTONIC, &ts);
#else
    clock_gettime(CLOCK_REALTIME, &ts);
#endif
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void publish_queue_depth(void) {
    if (g_metrics) g_metrics->slow_queue_depth = (unsigned long long)g_slow_count;
}

/* Record a queue wait into the shared high-water mark. Only the master writes
 * it, but workers read /metrics contents through the same table, so use CAS
 * instead of a plain store. */
static void record_slow_wait(long long queued_ms) {
    if (!g_metrics || queued_ms <= 0) return;
    long long wait = mono_ms() - queued_ms;
    if (wait < 0) wait = 0;
    unsigned long long cur = g_metrics->slow_wait_ms_max;
    while ((unsigned long long)wait > cur &&
           !__atomic_compare_exchange_n(&g_metrics->slow_wait_ms_max, &cur,
                                        (unsigned long long)wait, 0,
                                        __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        /* cur was refreshed by the failed CAS; retry while still larger */
    }
}

#if defined(__linux__)
static void ev_register(int fd) {
    struct epoll_event e;
    memset(&e, 0, sizeof(e));
    e.events = EPOLLIN;
    e.data.fd = fd;
    (void)epoll_ctl(g_kq, EPOLL_CTL_ADD, fd, &e);
}
/* Switch the interest on a registered fd. Level-triggered: the socket keeps
 * reporting writable for as long as there is room, which is exactly the
 * semantics a resumed sendfile() loop wants. */
static void ev_watch(int fd, int for_write) {
    struct epoll_event e;
    memset(&e, 0, sizeof(e));
    e.events = for_write ? EPOLLOUT : EPOLLIN;
    e.data.fd = fd;
    (void)epoll_ctl(g_kq, EPOLL_CTL_MOD, fd, &e);
}
static void ev_deregister(int fd) {
    (void)epoll_ctl(g_kq, EPOLL_CTL_DEL, fd, NULL);
}
#else
static void ev_register(int fd) {
    struct kevent ke;
    EV_SET(&ke, (uintptr_t)fd, EVFILT_READ, EV_ADD, 0, 0, NULL);
    (void)kevent(g_kq, &ke, 1, NULL, 0, NULL);
}
/* kqueue has one filter per direction: add EVFILT_WRITE to stream a body,
 * drop it again once the body is out and the connection is reading. The
 * read filter stays armed throughout so a peer close still surfaces as
 * EV_EOF instead of a stream nobody is listening to. */
static void ev_watch(int fd, int for_write) {
    struct kevent ke;
    EV_SET(&ke, (uintptr_t)fd, EVFILT_WRITE,
           for_write ? EV_ADD : EV_DELETE, 0, 0, NULL);
    (void)kevent(g_kq, &ke, 1, NULL, 0, NULL);
}
static void ev_deregister(int fd) {
    struct kevent ke;
    EV_SET(&ke, (uintptr_t)fd, EVFILT_READ, EV_DELETE, 0, 0, NULL);
    (void)kevent(g_kq, &ke, 1, NULL, 0, NULL);
}
#endif

static const char *find_header_end(const char *buf, size_t len) {
    for (size_t i = 0; i + 3 < len; i++) {
        if (buf[i] == '\r' && buf[i + 1] == '\n' &&
            buf[i + 2] == '\r' && buf[i + 3] == '\n') {
            return buf + i;
        }
    }
    return NULL;
}

static Conn *conn_by_fd(int fd) {
    for (int i = 0; i < EVENT_MAX_CONN; i++) {
        if (g_conns[i].in_use && g_conns[i].fd == fd) return &g_conns[i];
    }
    return NULL;
}

static void conn_release(Conn *c) {
    c->in_use = 0;
    c->fd = -1;
    c->sfd = -1;
    c->s_path = NULL;
    c->s_req = NULL;
    c->s_left = 0;
    c->s_sent = 0;
    c->s_temp = 0;
}

static void conn_close(Conn *c) {
    /* A stream interrupted mid-body (client gone, deadline sweep) still owns
     * a file descriptor, a temp file and the saved request: release them here
     * so every exit path - not just the happy one - leaves the slot clean. */
    if (c->sfd >= 0) {
        close(c->sfd);
        c->sfd = -1;
    }
    if (c->s_path) {
        if (c->s_temp) unlink(c->s_path);
        free(c->s_path);
        c->s_path = NULL;
    }
    free(c->s_req);
    c->s_req = NULL;
    ev_deregister(c->fd);
    close(c->fd);
    conn_release(c);
}

static void drain_slow_queue(void) {
    while (g_slow_head != g_slow_tail) {
        Conn *c = g_slow_queue[g_slow_head];
        if (!c->in_use || c->state != S_SLOW_PENDING) {
            /* Swept by the deadline timer while queued: its slot may already
             * be reused by a new connection, so never dispatch it. */
            g_slow_head = (g_slow_head + 1) % EVENT_MAX_CONN;
            if (g_slow_count > 0) g_slow_count--;
            publish_queue_depth();
            continue;
        }
        char tok = 0;
        if (!pool_claim_slot_nb(&tok)) {
            /* Pool saturated and this connection is waiting: add one more
             * worker when the config allows it (long AI/LLM jobs must not
             * starve the rest of the API). A fresh token lands before the
             * fork returns, so retry the claim right away. */
            if (pool_maybe_grow(g_slow_count)) continue;
            break; /* at the cap: wait for a token event */
        }
        record_slow_wait(c->queued_ms);
        if (pool_dispatch_fd(c->fd) < 0) {
            pool_return_token(tok);
            close(c->fd);
        } else {
            close(c->fd); /* master copy; the worker owns its own */
        }
        conn_release(c);
        g_slow_head = (g_slow_head + 1) % EVENT_MAX_CONN;
        if (g_slow_count > 0) g_slow_count--;
        publish_queue_depth();
    }
}

/* Answer a connection the pool could not serve in time. The socket is still
 * untouched (nothing was consumed), so a canned response is safe to write and
 * Retry-After keeps a polling client from hammering the queue. */
static void send_pool_busy(int fd) {
    static const char resp[] =
        "HTTP/1.1 503 Service Unavailable\r\n"
        "Retry-After: 1\r\n"
        "Content-Type: text/plain; charset=utf-8\r\n"
        "Content-Length: 29\r\n"
        "Connection: close\r\n"
        "\r\n"
        "worker pool saturated, retry\n";
    /* gcc -Wunused-result: 赋值给变量才能消除告警，(void) 强转不行 */
    ssize_t sent = write(fd, resp, sizeof resp - 1);
    (void)sent;
}

/* Classify the just-peeked request as slow and park it on the queue. Any
 * response state built for the fast path is discarded (the worker rebuilds
 * it from the untouched socket buffer). */
static void go_slow(Conn *c) {
    METRICS_INC_AT(requests_total, 1); /* handed to the blocking pool */
    ev_deregister(c->fd);
    c->state = S_SLOW_PENDING;
    c->deadline = time(NULL) + SLOW_QUEUE_WAIT_SECONDS;
    if ((g_slow_tail + 1) % EVENT_MAX_CONN == g_slow_head) {
        conn_close(c); /* queue full: drop rather than deadlock */
        return;
    }
    g_slow_queue[g_slow_tail] = c;
    g_slow_tail = (g_slow_tail + 1) % EVENT_MAX_CONN;
    c->queued_ms = mono_ms();
    g_slow_count++;
    publish_queue_depth();
    drain_slow_queue();
}

static int want_keep_alive(const HttpRequest *req) {
    int ka = (strncmp(req->protocol, "HTTP/1.1", 8) == 0);
    if (req->connection[0]) {
        if (strncasecmp(req->connection, "close", 5) == 0) ka = 0;
        else if (strncasecmp(req->connection, "keep-alive", 10) == 0) ka = 1;
    }
    return ka;
}

static void recv_consume(int fd, int n) {
    char scratch[1024];
    while (n > 0) {
        int want = n < (int)sizeof(scratch) ? n : (int)sizeof(scratch);
        ssize_t r = recv(fd, scratch, (size_t)want, 0);
        if (r <= 0) break;
        n -= (int)r;
    }
}

/* Serve a fast request to completion: serialize, send, then either loop
 * back to header-read on keep-alive or close. Mirrors handle_client's
 * post-dispatch serialization (error-page fill, default content type,
 * keep-alive accounting). */
static void fast_serve(Conn *c, HttpRequest *req, HttpResponse *resp, size_t hdr_len, int force_close) {
    /* Same global CORS layer as handle_client: the event-loop fast path
     * serves every GET/HEAD (static, /health, framework routes) without
     * going through handle_client, so it needs the call too. */
    apply_cors_headers(req, resp);
    if (resp->body == NULL && resp->stream_path == NULL &&
        resp->status_code != 0 && resp->status_code != 304) {
        set_error_response(resp, resp->status_code, resp->status_text);
    }
    if (resp->content_type[0] == '\0') {
        strcpy(resp->content_type, "text/html");
    }

    int head_only = (strcmp(req->method, "HEAD") == 0);
    int keep_alive = want_keep_alive(req) && !force_close;
    char raw[MAX_RESPONSE_SIZE];
    int raw_len = 0;
    int body_sent = build_response(resp, head_only, keep_alive, raw, &raw_len);

    recv_consume(c->fd, (int)hdr_len); /* drop the peeked header */

    /* Non-blocking send (accept_http set O_NONBLOCK): a full send buffer is
     * "come back later", not a dead peer. Wait for room instead of abandoning
     * a response whose Content-Length already promised every byte. Bounded so
     * one stalled client cannot pin the loop forever - after that we drop the
     * connection exactly as the old code did, only now it takes a real stall
     * rather than the first full socket buffer. */
    int off = 0;
    while (off < raw_len) {
        ssize_t sw = send(c->fd, raw + off, (size_t)(raw_len - off), 0);
        if (sw < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            struct pollfd pfd;
            pfd.fd = c->fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            if (poll(&pfd, 1, FAST_SEND_WAIT_MS) <= 0) {
                keep_alive = 0;
                break;
            }
            continue;
        }
        if (sw <= 0) {
            keep_alive = 0;
            break;
        }
        off += (int)sw;
    }
    if (off < raw_len) {
        /* Headers went out promising a body the client never got. Log 0 body
         * bytes rather than the intended length, so a truncated response is
         * visible in the access log instead of looking like a clean 200. */
        body_sent = 0;
    }
    /* MAX_RESPONSE_SIZE only bounds the header block plus the portion of the
     * body that fits beside it; a dynamic body can be far larger (a 14.5MB
     * asset download). Stream the uncopied tail so Content-Length is honest. */
    if (off >= raw_len && !head_only && resp->body && !resp->stream_path &&
        resp->body_length > body_sent) {
        int b = body_sent;
        while (b < resp->body_length) {
            ssize_t w = send(c->fd, resp->body + b,
                             (size_t)(resp->body_length - b), 0);
            if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                struct pollfd pfd;
                pfd.fd = c->fd;
                pfd.events = POLLOUT;
                pfd.revents = 0;
                if (poll(&pfd, 1, FAST_SEND_WAIT_MS) <= 0) break;
                continue;
            }
            if (w <= 0) break;
            b += (int)w;
        }
        body_sent = b;
    }

    log_request(c->ip_str, req, resp->status_code, body_sent);
    METRICS_INC_AT(requests_total, 0); /* served on the fast path */
    free(resp->body);
    if (resp->stream_path) {
        /* HEAD on a large file: build_response already answered with the
         * headers, and nothing reads the body - free the path instead of
         * leaking the strdup() the static layer handed over. */
        if (resp->stream_is_temp) unlink(resp->stream_path);
        free(resp->stream_path);
        resp->stream_path = NULL;
    }
    free(req->body);

    c->served++;
    if (!keep_alive || c->served >= MAX_KEEPALIVE_REQUESTS ||
        resp->status_code >= 500 || g_shutdown_requested) {
        conn_close(c);
        return;
    }
    c->state = S_READ_HEADER;
    c->deadline = time(NULL) + KEEPALIVE_TIMEOUT_SECONDS;
}

/* Bounded wait for socket room on a small buffer (headers). EAGAIN on the
 * loop socket means "later", not "dead peer", so wait - but not forever:
 * past FAST_SEND_WAIT_MS the client is considered stalled. */
static int send_now(int fd, const char *buf, int len) {
    int off = 0;
    while (off < len) {
        ssize_t sw = send(fd, buf + off, (size_t)(len - off), 0);
        if (sw < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            if (poll(&pfd, 1, FAST_SEND_WAIT_MS) <= 0) return -1;
            continue;
        }
        if (sw <= 0) return -1;
        off += (int)sw;
    }
    return 0;
}

/* Retire a streamed response: log what actually went out, release the file /
 * request copy, then either resume reading (keep-alive) or close. */
static void stream_end(Conn *c, int completed) {
    if (c->sfd >= 0) {
        close(c->sfd);
        c->sfd = -1;
    }
    if (c->s_path) {
        if (c->s_temp) unlink(c->s_path);
        free(c->s_path);
        c->s_path = NULL;
    }
    if (c->s_req) {
        /* Log the real byte count: a client that disappeared mid-transfer
         * must show up as a short response, not as a clean 200. */
        log_request(c->ip_str, c->s_req, c->s_status, (int)c->s_sent);
        free(c->s_req);
        c->s_req = NULL;
    }
    METRICS_INC_AT(requests_total, 0); /* served on the fast path */

    c->served++;
    if (!completed || !c->s_keep || c->served >= MAX_KEEPALIVE_REQUESTS ||
        c->s_status >= 500 || g_shutdown_requested) {
        conn_close(c);
        return;
    }
    c->state = S_READ_HEADER;
    c->deadline = time(NULL) + KEEPALIVE_TIMEOUT_SECONDS;
    ev_watch(c->fd, 0);
}

/* Push as much of the file as the socket accepts right now. Returns only on
 * EAGAIN (resume on the next writable event) or when the transfer ends. */
static void conn_write_stream(Conn *c) {
    while (c->s_left > 0) {
#if defined(__APPLE__)
        /* macOS argument order: sendfile(FILE fd, SOCKET fd, ...), and the
         * byte count is in/out - it reports the partial amount on EAGAIN. */
        off_t chunk_len = (off_t)c->s_left;
        ssize_t w = sendfile(c->sfd, c->fd, c->s_off, &chunk_len, NULL, 0);
        if (w < 0) {
            if (chunk_len > 0) {
                c->s_off += chunk_len;
                c->s_left -= (size_t)chunk_len;
                c->s_sent += (size_t)chunk_len;
            }
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                c->deadline = time(NULL) + STREAM_IDLE_TIMEOUT_SECONDS;
                return;
            }
            stream_end(c, 0);
            return;
        }
        c->s_off += chunk_len;
        c->s_left -= (size_t)chunk_len;
        c->s_sent += (size_t)chunk_len;
        if (chunk_len == 0) { /* file shorter than Content-Length promised */
            stream_end(c, 0);
            return;
        }
#else /* __linux__ */
        ssize_t w = sendfile(c->fd, c->sfd, &c->s_off, c->s_left);
        if (w < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                c->deadline = time(NULL) + STREAM_IDLE_TIMEOUT_SECONDS;
                return;
            }
            stream_end(c, 0);
            return;
        }
        if (w == 0) { /* premature EOF from the file */
            stream_end(c, 0);
            return;
        }
        c->s_left -= (size_t)w;
        c->s_sent += (size_t)w;
#endif
        c->deadline = time(NULL) + STREAM_IDLE_TIMEOUT_SECONDS;
    }
    stream_end(c, 1);
}

/* Take over a stream_path response in the loop: headers go out inline (a few
 * hundred bytes), the body is pumped by conn_write_stream as the socket
 * drains. Nothing blocks here, so a multi-MB asset neither occupies a worker
 * nor delays any other request. */
static void stream_begin(Conn *c, HttpRequest *req, HttpResponse *resp, size_t hdr_len) {
#if defined(__APPLE__) || defined(__linux__)
    int sfd = open(resp->stream_path, O_RDONLY);
    if (sfd >= 0) {
        /* Same serialization the fast path applies before build_response. */
        apply_cors_headers(req, resp);
        if (resp->content_type[0] == '\0') {
            strcpy(resp->content_type, "text/html");
        }
        int keep_alive = want_keep_alive(req);
        char raw[MAX_RESPONSE_SIZE];
        int raw_len = 0;
        (void)build_response(resp, 1 /* headers only */, keep_alive, raw, &raw_len);

        recv_consume(c->fd, (int)hdr_len); /* drop the peeked header */
        if (send_now(c->fd, raw, raw_len) < 0) {
            close(sfd);
            free(resp->body);
            if (resp->stream_is_temp) unlink(resp->stream_path);
            free(resp->stream_path);
            conn_close(c);
            return;
        }

        HttpRequest *copy = malloc(sizeof *copy);
        if (copy) {
            memcpy(copy, req, sizeof *copy);
            copy->body = NULL;        /* owned by the caller's request */
            copy->body_temp_path = NULL;
        } else {
            keep_alive = 0; /* no request copy means no log line: close after */
        }
        char *path = strdup(resp->stream_path);
        if (!path) {
            close(sfd);
            free(copy);
            free(resp->body);
            if (resp->stream_is_temp) unlink(resp->stream_path);
            free(resp->stream_path);
            conn_close(c);
            return;
        }

        c->sfd = sfd;
        c->s_off = resp->stream_offset;
        c->s_left = (size_t)resp->body_length;
        c->s_sent = 0;
        c->s_status = resp->status_code;
        c->s_keep = keep_alive;
        c->s_temp = resp->stream_is_temp;
        c->s_path = path;
        c->s_req = copy;

        free(resp->body);
        free(resp->stream_path); /* the copy above owns the name now */
        resp->stream_path = NULL;
        resp->body = NULL;

        c->state = S_WRITE_STREAM;
        c->deadline = time(NULL) + STREAM_IDLE_TIMEOUT_SECONDS;
        ev_watch(c->fd, 1);
        conn_write_stream(c); /* the socket usually has room right away */
        return;
    }
    /* open() failed: let a worker handle it, it will report the real error. */
#endif
    free(resp->body);
    if (resp->stream_is_temp) unlink(resp->stream_path);
    free(resp->stream_path);
    go_slow(c);
}

static void conn_readable(Conn *c) {
    char tmp[MAX_REQUEST_SIZE];
    ssize_t n = recv(c->fd, tmp, sizeof(tmp), MSG_PEEK | MSG_DONTWAIT);
    if (n <= 0) {
        conn_close(c); /* EOF / reset */
        return;
    }

    const char *hdr_end = find_header_end(tmp, (size_t)n);
    if (!hdr_end) {
        if (n >= (ssize_t)sizeof(tmp)) {
            /* RFC 9110 9.5.6: framing is unrecoverable. */
            HttpResponse r;
            memset(&r, 0, sizeof(r));
            set_error_response(&r, 431, "Request Header Fields Too Large");
            HttpRequest q;
            memset(&q, 0, sizeof(q));
            snprintf(q.remote_addr, sizeof(q.remote_addr), "%s", c->ip_str);
            strcpy(q.method, "GET");
            fast_serve(c, &q, &r, (size_t)n, 1);
        }
        return; /* wait for more bytes */
    }

    size_t hdr_len = (size_t)(hdr_end + 4 - tmp);
    if (time(NULL) >= c->deadline) {
        HttpRequest q;
        memset(&q, 0, sizeof(q));
        snprintf(q.remote_addr, sizeof(q.remote_addr), "%s", c->ip_str);
        strcpy(q.method, "GET");
        HttpResponse r;
        memset(&r, 0, sizeof(r));
        set_error_response(&r, 408, "Request Timeout");
        fast_serve(c, &q, &r, hdr_len, 1);
        return;
    }

    HttpRequest req;
    HttpResponse resp;
    memset(&req, 0, sizeof(req));
    memset(&resp, 0, sizeof(resp));
    snprintf(req.remote_addr, sizeof(req.remote_addr), "%s", c->ip_str);

    if (parse_request(tmp, &req) < 0) {
        set_error_response(&resp, 400, "Bad Request");
        fast_serve(c, &req, &resp, hdr_len, 0);
        return;
    }
    if (g_rate_limit_rps > 0 &&
        !rate_limit_allow(rate_limit_key_from_peer((struct sockaddr *)&c->peer,
                                                   c->peer_len, &req))) {
        set_error_response(&resp, 429, "Too Many Requests");
        resp.retry_after = 1;
        fast_serve(c, &req, &resp, hdr_len, 1);
        return;
    }
    /* /logout 与 /login 豁免 Basic Auth：登出/切账号端点必须能在无凭据或旧凭据
     * 场景下可达（它自身只把 realm 计数 +1，无敏感数据），/login 是唯一入口。
     * Session cookie 与 http.c 的 gate 同规则，两处必须一起改。 */
    int auth_ok = is_login_path(req.path) || is_logout_path(req.path) ||
                  is_public_path(req.path) || auth_session_valid(req.cookie) ||
                  check_basic_auth(req.authorization);
    if (!auth_ok) {
        set_error_response(&resp, 401, "Unauthorized");
        /* realm 用 auth_realm_current()：计数 N>0 时 "<realm>#N"，浏览器旧凭据
         * 缓存桶按 (origin,realm) 分桶，realm 一变旧缓存失效 → 重新弹框。 */
        resp.auth_realm = auth_realm_current();
        /* Session 能力开启时给出 HTML 表单入口（见 http.c 的同款分支）。
         * back= 回带原始路径，让登录成功后回到用户实际想去的页面；snprintf
         * 在超长时截断而不是丢弃，路径已受 MAX_PATH_SIZE 约束。 */
        if (auth_session_enabled()) {
            snprintf(resp.location, sizeof(resp.location), "/login?back=%s", req.path);
            snprintf(resp.auth_login_hint, sizeof(resp.auth_login_hint), "1");
        }
        /* Same as the http.c gate: keep fetch().json() clients off the HTML
         * error page. */
        auth_401_as_json(&resp, req.path);
        fast_serve(c, &req, &resp, hdr_len, 1);
        return;
    }

    if (g_vite_upstream_port > 0 &&
        is_websocket_upgrade(tmp, (size_t)n)) {
        go_slow(c); /* HMR tunnel runs on a blocking worker */
        return;
    }
    if (!is_fast_request(&req)) {
        go_slow(c);
        return;
    }
    /* A registered dynamic route is only "fast" while its handler finishes
     * instantly — and a handler can block for as long as the work takes:
     * upstream HTTP, disk, model calls, SSH probes. Serving one inline
     * stalls the entire fast-path loop, so a single slow API GET serialises
     * every other request in the process, static assets included (measured:
     * 8 concurrent body-less GETs at 0.2s each completed 0.21/0.41/…/1.66s
     * while a 0.6ms stylesheet waited 1.4s). Routes therefore always take
     * the blocking pipeline; only static files and SPA fallback stay inline. */
    if (framework_route_matches(&req)) {
        go_slow(c);
        return;
    }

    process_request(&req, &resp, c->fd);
    if (resp.stream_path) {
        /* Body too big for the in-buffer path. HEAD only needs the headers
         * build_response already produced; a GET streams from this loop, so a
         * large download no longer parks a worker for its whole duration. */
        if (strcmp(req.method, "HEAD") == 0) {
            fast_serve(c, &req, &resp, hdr_len, 0);
            return;
        }
        stream_begin(c, &req, &resp, hdr_len);
        return;
    }
    fast_serve(c, &req, &resp, hdr_len, 0);
}

static void accept_http(int server_fd) {
    for (;;) {
        struct sockaddr_storage ca;
        socklen_t cl = sizeof(ca);
        int fd = accept(server_fd, (struct sockaddr *)&ca, &cl);
        if (fd < 0) {
            if (errno == EINTR) continue;
            break; /* EAGAIN etc.: no more pending */
        }
        int fl = fcntl(fd, F_GETFL, 0);
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
        int nodelay = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

        Conn *c = NULL;
        for (int i = 0; i < EVENT_MAX_CONN; i++) {
            if (!g_conns[i].in_use) { c = &g_conns[i]; break; }
        }
        if (!c) {
            close(fd);
            continue;
        }
        c->fd = fd;
        c->state = S_READ_HEADER;
        memcpy(&c->peer, &ca, (size_t)cl);
        c->peer_len = cl;
        sockaddr_to_str((struct sockaddr *)&c->peer, c->ip_str, sizeof(c->ip_str));
        c->served = 0;
        c->sfd = -1;
        c->s_path = NULL;
        c->s_req = NULL;
        c->s_left = 0;
        c->deadline = time(NULL) + g_request_timeout_seconds;
        c->in_use = 1;
        ev_register(fd);
    }
}

static void accept_fcgi(int server_fd4, int server_fd6, int fcgi_fd) {
    struct sockaddr_un client_sa;
    socklen_t client_len = sizeof(client_sa);
    int client_fd = accept(fcgi_fd, (struct sockaddr *)&client_sa, &client_len);
    if (client_fd < 0) return;
    pid_t pid = fork();
    if (pid == 0) {
        close(fcgi_fd);
        /* don't leak the listening sockets into the handler */
        if (server_fd4 >= 0) close(server_fd4);
        if (server_fd6 >= 0) close(server_fd6);
        if (g_kq >= 0) close(g_kq);
        int tfd = pool_token_fd();
        if (tfd >= 0) close(tfd);
        fastcgi_handle_connection(client_fd);
        _exit(0);
    } else if (pid > 0) {
        close(client_fd);
    } else {
        close(client_fd);
    }
}

int event_loop(int server_fd4, int server_fd6, int fcgi_fd) {
#if defined(__linux__)
    g_kq = epoll_create1(0);
#else
    g_kq = kqueue();
#endif
    if (g_kq < 0) {
        perror("kqueue/epoll");
        return -1;
    }

    /* Listeners must be non-blocking so accept() returns EAGAIN instead of
     * parking the whole loop when accept_http drains the backlog. */
    {
        int fl = fcntl(server_fd4, F_GETFL, 0);
        fcntl(server_fd4, F_SETFL, fl | O_NONBLOCK);
        if (server_fd6 >= 0) {
            fl = fcntl(server_fd6, F_GETFL, 0);
            fcntl(server_fd6, F_SETFL, fl | O_NONBLOCK);
        }
        if (fcgi_fd >= 0) {
            fl = fcntl(fcgi_fd, F_GETFL, 0);
            fcntl(fcgi_fd, F_SETFL, fl | O_NONBLOCK);
        }
    }

    ev_register(server_fd4);
    if (server_fd6 >= 0) ev_register(server_fd6);
    if (fcgi_fd >= 0) ev_register(fcgi_fd);
    /* The pool's token pipe must NOT be registered here, tempting as the
     * "wake me when a worker frees up" semantics are: it is a counting
     * semaphore pre-filled with one token per worker, so on an idle pool it
     * is *permanently* readable, and readiness is level-triggered — the
     * loop would spin at 100% CPU draining nothing (the handler only
     * consumes tokens when a slow connection is actually dispatched).
     * Slow-queue draining needs no notification anyway: go_slow() drains
     * synchronously when parking, and the loop top drains every iteration,
     * so dispatch latency after a token appears is bounded by the 100ms
     * epoll/kevent timeout below — imperceptible for CGI/SSE workloads. */

    while (g_server_running) {
        drain_slow_queue();
        pool_reap();

        if (g_reopen_log) {
            if (g_log_fp) fclose(g_log_fp);
            g_log_fp = fopen(g_log_path, "a");
            if (g_log_fp) fchmod(fileno(g_log_fp), 0600);
            g_reopen_log = 0;
        }
        if (g_resync) {
            g_resync = 0;
            printf("Catalog resync (SIGHUP): router sync + index rebuild...\n");
            fflush(stdout);
            router_sync_all();
            skills_init();
            mcp_init();
            router_register_tools();
            printf("Catalog resync done: %d skill(s), %d tool(s), %d mcp server(s).\n",
                   skills_count(), tools_count(), mcp_server_count());
            fflush(stdout);
        }

        LoopEvent evs[EVENT_EV_BATCH];
        int n = 0;
#if defined(__linux__)
        struct epoll_event ep_evs[EVENT_EV_BATCH];
        int epn = epoll_wait(g_kq, ep_evs, EVENT_EV_BATCH, 100);
        if (epn < 0 && errno == EINTR) continue;
        for (int i = 0; i < epn && i < EVENT_EV_BATCH; i++) {
            evs[i].fd = ep_evs[i].data.fd;
            evs[i].eof = (ep_evs[i].events & (EPOLLHUP | EPOLLERR)) != 0;
        }
        n = epn;
#else
        struct timespec ts = {0, 100 * 1000 * 1000}; /* 100ms: deadline sweep */
        struct kevent ks[EVENT_EV_BATCH];
        n = kevent(g_kq, NULL, 0, ks, EVENT_EV_BATCH, &ts);
        if (n < 0 && errno == EINTR) continue;
        for (int i = 0; i < n; i++) {
            evs[i].fd = (int)ks[i].ident;
            evs[i].eof = (ks[i].flags & EV_EOF) != 0;
        }
#endif
        if (n < 0) continue;

        for (int i = 0; i < n; i++) {
            int fd = evs[i].fd;
            if (evs[i].eof) {
                Conn *c = conn_by_fd(fd);
                if (c) conn_close(c);
                continue;
            }
            if (fd == server_fd4 || (server_fd6 >= 0 && fd == server_fd6)) {
                accept_http(fd);
            } else if (fcgi_fd >= 0 && fd == fcgi_fd) {
                accept_fcgi(server_fd4, server_fd6, fcgi_fd);
            } else {
                Conn *c = conn_by_fd(fd);
                if (!c) continue;
                if (c->state == S_WRITE_STREAM) {
                    conn_write_stream(c);
                } else if (c->state == S_READ_HEADER) {
                    conn_readable(c);
                }
            }
        }

        /* idle deadline sweep */
        time_t now = time(NULL);
        for (int i = 0; i < EVENT_MAX_CONN; i++) {
            if (g_conns[i].in_use && g_conns[i].deadline &&
                now >= g_conns[i].deadline) {
                if (g_conns[i].state == S_SLOW_PENDING) {
                    /* Waited out the pool: say so instead of resetting the
                     * connection. drain_slow_queue() skips the stale entry. */
                    record_slow_wait(g_conns[i].queued_ms);
                    send_pool_busy(g_conns[i].fd);
                    METRICS_INC(pool_rejected_total);
                }
                conn_close(&g_conns[i]);
            }
        }
    }

    close(g_kq);
    g_kq = -1;
    return 0;
}
